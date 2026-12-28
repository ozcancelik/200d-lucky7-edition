/* Crop mode for the 200D 1.0.1: 1x3 readout, for RAW video.
 *
 * Canon keeps the sensor register lists in RAM and sends them again whenever LiveView starts
 * (LV_SetGreset1, e032b670). One word is (register << 22) | value. We change words of the
 * 1080p lists (sensor drive mode 3), only while LiveView is off.
 *
 * Canon takes the raw frame size from a ROM table for every frame (e02f3e8c), so for taller frames
 * the pointers to that table are redirected to copies in RAM. Nothing is stored: a restart brings
 * everything back. See doc/200D.md.
 *
 *  0x65  n,n,2n+1,n: vertical step 3 in 1080p, 5 in 720p, 1 in x5 zoom
 *  0x64  last digit n+1; the others are not understood
 *  0x68  line window in Bayer pairs: start << 11 | end
 *  0x93  line count: pairs / step + 7 in 1080p and 720p, lines + 37 in x5 zoom
 *
 * The other three words are for the engine that receives the sensor data (list 2, 1080p):
 *  d0006804  last line << 16 | last column. Two lines per unit and first line 2, so 0x247 is 1164 lines
 *            (720p: 0x1a4, 838 lines). In x5 zoom one line per unit: 0x4b3, 1202 lines.
 *  0x2c  in x5 zoom the same line as the sleep line below; 598 in 1080p. Raised with it (a guess).
 *  d0006014, d0006024  frame timer at LiveView start, always last line + 1; the fps timer replaces it
 */
#include <module.h>
#include <dryos.h>
#include <menu.h>
#include <config.h>
#include <property.h>
#include <lens.h>
#include <raw.h>
#include <fio-ml.h>
#include <string.h>
#include <patch.h>
#include <timer.h>
#include <powersave.h>
#include <zebra.h>
#include <bmp.h>
#include "stabilize.h"

#define CTX_SHOOT_TASK 0

#define REG(r, v)   (((uint32_t)(r) << 22) | (v))
#define DRIVE_STATE 0x1c768     /* +4: sensor drive mode, +0xC: lines per frame */
#define RAW_PATH    0x2d338     /* see consts.h, LV_RAW_PATH_* */

/* Canon's "Movie digital IS", property 0x80000055 (8 bytes): the copy its menus use (e048806e). Second word: 0 is off. */
#define DIGITAL_IS  0xe700

/* Canon's own movie recording, see h264.c; RECORDING does not know about it */
#define CANON_RECORDING (MEM(0x6700) != 0)

#define RAW_WIDTH   2096
#define RAW_HEIGHT  1164        /* Canon's, 1080p */
#define RAW_BLACK   34          /* lines above the image */

/* Canon's only LiveView raw buffer, sized for the 4288x1202 frame of x5 zoom; the next one starts at 0x5c69f600 */
#define RAW_BUFFER      0x5be05400
#define RAW_BUFFER_SIZE (0x5c69f600 - 0x5be05400)

/* PreproImageSize in Canon's PathParamController.c: 4 modes of 3 width/height pairs, then PreproCorParam.
 * Mode 1 is 1080p; its first pair is the raw frame. */
#define SIZE_TABLE      0xe0c2d178
#define SIZE_PTR_FRAME  0xe02f4210      /* used by e02f3e8c only: raw DMA size, every frame */
#define SIZE_PTR_ENGINE 0xe02f4734      /* used by e02f4356 only: correction engines, at LiveView start */
#define SIZE_WORDS      24
#define ENGINE_BEFORE   16              /* words e02f4356 reads before the table */
#define ENGINE_WORDS    72
#define MODE1_HEIGHT    7

/* Raw units between the sensor and the LiveView engine; each has the number of its last line (and column) in a table.
 * With Canon's 1163 the engine got 1164 lines per frame, waited for 2454 and finished in every third frame:
 * "EngineError", black screen. e02f4356 reads the tables at LiveView start, through three pointers. */
#define UNIT_TABLES     0xe0c2cb80
#define UNIT_WORDS      432             /* up to e0c2d240 */
#define ENGINE_LAST     5               /* d0037b8c, in engine_sizes */
static const struct { uint32_t addr; uint32_t old; } unit_pointers[] = {
    { 0xe02f4708, 0xe0c2ccb0 },
    { 0xe02f47d8, 0xe0c2ce38 },
    { 0xe02f47dc, 0xe0c2cfb8 },
};
/* registers and their values for 1080p */
static const struct { uint32_t addr; uint32_t reg; uint32_t columns; } unit_last[] = {
    { 0xe0c2cd58, 0xd00376cc, 0x20b },
    { 0xe0c2cda8, 0xd00375b4, 0x20b },
    { 0xe0c2cdf8, 0xd0037ad0, 0x20b },
    { 0xe0c2ce48, 0xd006e698, 0x20b },
    { 0xe0c2cee8, 0xd0008184, 0 },      /* lines only */
    { 0xe0c2cfc8, 0xd0037a70, 0x20b },
    { 0xe0c2d038, 0xd0008518, 0x20b },
    { 0xe0c2d0e8, 0xd0008548, 0x20b },
};
static uint32_t unit_tables[UNIT_WORDS];

static volatile uint32_t frame_sizes[SIZE_WORDS];
static volatile uint32_t engine_sizes[ENGINE_WORDS];
static int size_patch = 0;              /* 0: not tried, 1: active, -1: failed */

/* LiveView picture: Canon shrinks 1920x1080 to 720x408 in memory (e01a2730) and works out the ratio and
 * the DMA size from this table for every frame. The display then shows the 736x408 buffer as it is.
 * A third of the height undoes the 1x3 stretch; ratio 17/135 instead of 17/45. 288 lines for all of 2420. */
#define SHRINK_TABLE    0xe10c583c      /* buffer w, h, 0, 0, picture w, h */
#define SHRINK_WORDS    6
#define SHRINK_HEIGHT   5
#define LV_WIDTH        736
#define LV_HEIGHT       408
static const uint32_t shrink_pointers[] = {
    0xe10c59b0, 0xe10c5a30, 0xe10c5ab0, 0xe10c5f70, 0xe10c5ff0, 0xe10c6070, 0xe10c60f0 };
#define DISP_VRAM_PTR   0x7b64          /* DISP_VRAM_STRUCT_PTR in consts.h */
static const uint32_t lv_buffers[] = { 0x5f3efe00, 0x5f7f5400, 0x5fbfaa00 };  /* YUV422_LV_BUFFER_* in consts.h */
static volatile uint32_t shrink_sizes[SHRINK_WORDS];
static int shrink_patch = 0;            /* 0: not tried, 1: active, -1: failed */
static CONFIG_INT("crop200d.canon_crop", canon_crop, 0);     /* menu: 0 whole frame, 1 only the lines Canon would show. Both with correct proportions */
static int preview_refused = 0;

/* Where the picture goes on the screen. For every frame Canon asks e0142418 for the rectangles (e01c11ee) and gets
 * pointers to ROM tables, {720,480, 0,36, 720,408} for the camera's display. The function that answers is called
 * through a table of functions, and the pointer to that table is in RAM: no ROM patch needed. */
#define RECT_FUNCS_PTR  0x6598
#define RECT_FUNCS      0xe0a96f7c
#define RECT_FUNC       (0x48 / 4)
#define RECT_FUNC_ADDR  0xe02f309d
#define RECT_CALLER     0xe01c120b      /* return address in e01c11ee, camera's display only */
#define RECT_WORDS      64
#define RECT_Y          36
static uint32_t rect_funcs[RECT_WORDS];
static uint32_t picture_rect[6];
static volatile int picture_height = 0; /* 0: Canon's place */
static volatile int picture_shift = 0;  /* down from the middle */

/* Which lines LiveView uses. Canon crops 2000x1126 from the 2096x1164 raw frame, keeps 1992x1120 and resizes that to
 * 1920x1080 (27/28) and 1280x720 (9/14). For 1080p at 24-30 fps all of it comes from these two entries (e017ccd8). */
#define LV_ENTRY_A      0xe10c65c4      /* pointer to the sizes, pointer to the ratios */
#define LV_ENTRY_B      0xe10c65e4
#define LV_SIZES_A      0xe10c597c
#define LV_SIZES_B      0xe10c59bc
#define LV_CROP         0xe10c494c
#define LV_RATES        0xe10c3640
#define LV_RATIO        0xe10bc7d0
static uint32_t lv_sizes[2][16];
static uint32_t lv_crop[34];
static uint32_t lv_rates[7];
static uint32_t lv_ratio[18];
#define LV_PATH1        0xe10c50bc      /* first path's output: pitch, lines, left, top, width, lines */
static uint32_t path1_size[6];
static volatile int vsync_count = 0;
static int whole_patch = 0;             /* 0: not tried, 1: active, -1: failed */
static int whole_applied = 0;           /* menu choice these tables are made for, 0: Canon's */

/* Canon shows the picture only after three hardware paths report the end of the frame: the 1920x1080 picture (1),
 * a 640x360 one (2) and an analysis unit at d0051000 (4). The third one writes 250 bytes for every line, to a buffer
 * made for 1126 lines. The first word of this table switches it on (e0129278). It has to stay off for taller frames. */
#define PATH3_PTR       0xe10bbdb8      /* 1080p's entry in the list of tables */
#define PATH3_TABLE     0xe10bc260
#define PATH3_WORDS     14
#define PATHS           0x2dc30         /* +4 paths of a frame, +8 same for the input side, +0x14 +0x18 ready ones */
#define PATH3_ON        0x2dc70
static uint32_t path3_table[PATH3_WORDS];
/* The second path shrinks twice: by a ratio (Canon: never below 0.53) and then by a whole number (1, 2, 3, 4, 8, 16).
 * The crop window needs more lines than the ratios use. Canon has 6 more, and with 6 no picture came for 1152 lines
 * and up; with 46 all of 1500, 2040, 2160 and 2370 worked (test 14). Where between 6 and 46 the limit is: not known. */
static const struct { int max_lines; int margin; } variants[] = {
    { 9999, 46 },                       /* all lines */
    { 1120,  6 },                       /* from the middle, in case the first one gives no picture */
};
static int variant = 0;                 /* COUNT(variants): none works, Canon's crop */
static int variant_ok = 0;              /* pictures came with this one */
static int variant_applied = 0;

/* image lines of each preset. RAW video records two more. */
static const int lines[] = { 0, 2420, 2000, 2160 };
static const char * preset_names[] = { "OFF", "5.7K 2420p", "5.7K 2000p", "5.7K 2160p" };
#define PRESET_30P  3       /* the sensor sleeps at line 1100 and wakes up at 1210; 2420 lines would need 1230 */

/* Canon puts the sensor and the engine input to sleep after the last line of each frame ("SetPSave") and wakes
 * them up before the next one ("ResetPSave"). Both lines come from tables in RAM, one row per LiveView mode, one
 * column per frame rate; registers 0x41-0x46 and the engine's line timer are worked out from them at LiveView
 * start. Row 5 is 1080p: sleep at 585 for 582 line pairs. x5 zoom sleeps at 1207 and uses the same wake lines. */
#define TIMING_PTR      0xdf20
#define SLEEP_TABLE     0x390
#define WAKE_TABLE      0x558
#define TIMING_ROW      (5 * 24)
#define TIMING_RATES    5               /* 60, 50, 30, 25, 24 */
#define SLEEP_LINE      585

#define WORDS 9
static const uint32_t words[WORDS] = { 0x2648c, 0x26490, 0x264e8, 0x26950, 0x2697c, 0x2b934, 0x27d74, 0x27d7c, 0x26464 };

static int sleep_line(int choice)
{
    return choice ? (lines[choice] + RAW_BLACK) / 2 + 3 : SLEEP_LINE;
}

static void get_values(int choice, uint32_t *v)
{
    int last = choice ? (lines[choice] + RAW_BLACK) / 2 + 1 : 0x247;
    v[5] = (last << 16) | 0x429;
    v[6] = v[7] = last + 1;
    v[8] = REG(0x2c, sleep_line(choice) + 13);

    if (!choice)
    {
        /* Canon, 3x3 */
        v[0] = REG(0x64, 0x222202);
        v[1] = REG(0x65, 0x101301);
        v[2] = v[4] = REG(0x93, 572);
        v[3] = REG(0x68, 0x5c756);
        return;
    }
    /* same center as Canon's window, pair 1031 */
    int pairs = lines[choice] / 2;
    int start = 1031 - pairs / 2;
    v[0] = REG(0x64, 0x222201);
    v[1] = REG(0x65, 0x000100);
    v[2] = v[4] = REG(0x93, pairs + 7);
    v[3] = REG(0x68, (start << 11) | (start + pairs));
}

/* After a crash ML does not load modules at the next start, so a saved preset cannot lock the camera. */
static CONFIG_INT("crop200d.preset", wanted, 0);         /* at 24 and 25 fps */
static CONFIG_INT("crop200d.preset30", wanted_30p, 0);   /* 1: PRESET_30P at 30 fps */
static int applied = 0;         /* what the RAM lists hold now */
static int check_pending = 0;   /* the frames were not checked yet since the last change */
static int refused = 0;
static int height_refused = 0;

/* all or nothing, and only over values we know */
static int write_words(int from, int to)
{
    int ok = 1;
    uint32_t a[COUNT(words)], b[COUNT(words)];
    get_values(from, a);
    get_values(to, b);
    uint32_t old = cli();
    for (int i = 0; i < COUNT(words); i++)
        if (MEM(words[i]) != a[i]) ok = 0;
    for (int i = 0; ok && i < COUNT(words); i++)
        MEM(words[i]) = b[i];
    sei(old);
    return ok;
}

/* call only while LiveView is off. Rates without room for the taller frame keep Canon's line (30p: wakes up at 1210). */
static int write_sleep_line(int from, int to)
{
    uint32_t base = MEM(TIMING_PTR);
    uint32_t addr = base & 0x3FFFFFFF;
    if ((base & 3) || addr < 0x100000 || addr > 0x10000000)
    {
        return 0;
    }
    volatile uint16_t *sleep = (volatile uint16_t *) (base + SLEEP_TABLE + TIMING_ROW);
    volatile uint16_t *wake  = (volatile uint16_t *) (base + WAKE_TABLE + TIMING_ROW);
    int ok = 1;
    for (int i = 0; i < TIMING_RATES; i++)
        if (sleep[i] != SLEEP_LINE && sleep[i] != sleep_line(from)) ok = 0;
    for (int i = 0; ok && i < TIMING_RATES; i++)
        sleep[i] = sleep_line(to) + 20 < wake[i] ? sleep_line(to) : SLEEP_LINE;
    return ok;
}

/* Canon's raw path, 1080p, writing to the buffer we know */
static int raw_path_ok(void)
{
    return MEM(DRIVE_STATE + 4) == 3
        && MEM(RAW_PATH) == 1 && MEM(RAW_PATH + 0x14) == 0 && MEM(RAW_PATH + 0x18) == 23
        && MEM(RAW_PATH + 0x38) == RAW_WIDTH
        && ((uint32_t) raw_info.buffer & 0x3FFFFFFF) == (RAW_BUFFER & 0x3FFFFFFF);
}

static int raw_pitch(void)
{
    return RAW_WIDTH * MEM(RAW_PATH + 0x24) / 8;
}

/* call only while LiveView is off */
static void redirect_size_tables(void)
{
    static const uint32_t expected[6] = { RAW_WIDTH, RAW_HEIGHT, 0x5c0, RAW_HEIGHT, 0x5c0, RAW_HEIGHT };
    size_patch = -1;
    for (int i = 0; i < COUNT(expected); i++)
    {
        if (MEM(SIZE_TABLE + 24 + i * 4) != expected[i])
        {
            return;
        }
    }
    for (int i = 0; i < COUNT(unit_last); i++)
    {
        uint32_t last = unit_last[i].columns ? ((RAW_HEIGHT - 1) << 16 | unit_last[i].columns) : RAW_HEIGHT - 1;
        if (MEM(unit_last[i].addr) != unit_last[i].reg || MEM(unit_last[i].addr + 4) != last)
        {
            return;
        }
    }
    if (MEM(SIZE_TABLE - 0x40 + 16) != 0xd0037b8c || MEM(SIZE_TABLE - 0x40 + 20) != 0x48b020b)
    {
        return;
    }
    for (int i = 0; i < UNIT_WORDS; i++)   unit_tables[i]  = MEM(UNIT_TABLES + i * 4);
    for (int i = 0; i < SIZE_WORDS; i++)   frame_sizes[i]  = MEM(SIZE_TABLE + i * 4);
    for (int i = 0; i < ENGINE_WORDS; i++) engine_sizes[i] = MEM(SIZE_TABLE + (i - ENGINE_BEFORE) * 4);

    struct patch patches[] = {
        {
            .addr = (uint8_t *) SIZE_PTR_FRAME,
            .old_value = SIZE_TABLE,
            .new_value = (uint32_t) frame_sizes,
            .size = 4,
            .description = "crop200d: raw frame size table",
        },
        {
            .addr = (uint8_t *) SIZE_PTR_ENGINE,
            .old_value = SIZE_TABLE,
            .new_value = (uint32_t) &engine_sizes[ENGINE_BEFORE],
            .size = 4,
            .description = "crop200d: correction engine size table",
        },
        { .size = 4 }, { .size = 4 }, { .size = 4 },
    };
    for (int i = 0; i < COUNT(unit_pointers); i++)
    {
        if (MEM(unit_pointers[i].addr) != unit_pointers[i].old)
        {
            return;
        }
        patches[2 + i].addr = (uint8_t *) unit_pointers[i].addr;
        patches[2 + i].old_value = unit_pointers[i].old;
        patches[2 + i].new_value = (uint32_t) unit_tables + unit_pointers[i].old - UNIT_TABLES;
        patches[2 + i].description = "crop200d: raw unit table";
    }
    int err = apply_patches(patches, COUNT(patches));
    int ok = !err && MEM(SIZE_PTR_FRAME) == (uint32_t) frame_sizes
                  && MEM(SIZE_PTR_ENGINE) == (uint32_t) &engine_sizes[ENGINE_BEFORE];
    for (int i = 0; i < COUNT(unit_pointers); i++)
        if (MEM(unit_pointers[i].addr) != (uint32_t) unit_tables + unit_pointers[i].old - UNIT_TABLES) ok = 0;
    if (ok) size_patch = 1;
}

/* call only while LiveView is off */
static void redirect_shrink_table(void)
{
    static const uint32_t expected[SHRINK_WORDS] = { LV_WIDTH, 480, 0, 0, 720, LV_HEIGHT };
    struct patch patches[COUNT(shrink_pointers)];
    shrink_patch = -1;
    int ok = 1;
    for (int i = 0; i < SHRINK_WORDS; i++)
    {
        shrink_sizes[i] = MEM(SHRINK_TABLE + i * 4);
        if (shrink_sizes[i] != expected[i]) ok = 0;
    }
    memset(patches, 0, sizeof(patches));
    for (int i = 0; i < COUNT(shrink_pointers); i++)
    {
        if (MEM(shrink_pointers[i]) != SHRINK_TABLE) ok = 0;
        patches[i].addr = (uint8_t *) shrink_pointers[i];
        patches[i].old_value = SHRINK_TABLE;
        patches[i].new_value = (uint32_t) shrink_sizes;
        patches[i].size = 4;
        patches[i].description = "crop200d: LiveView picture size";
    }
    if (!ok)
    {
        return;
    }
    int err = apply_patches(patches, COUNT(patches));
    ok = !err;
    for (int i = 0; i < COUNT(shrink_pointers); i++)
        if (MEM(shrink_pointers[i]) != (uint32_t) shrink_sizes) ok = 0;
    if (ok) shrink_patch = 1;
}

/* called by Canon for every frame */
static int picture_rect_hook(uint32_t *p)
{
    int ret = ((int (*)(uint32_t *)) RECT_FUNC_ADDR)(p);
    int height = picture_height;
    /* p is the bottom of the caller's stack frame, so the word below it is the return address */
    if (height && p[-1] == RECT_CALLER)
    {
        uint32_t *rect = (uint32_t *) p[6];
        if (rect && rect[2] == 0 && rect[3] == RECT_Y && rect[4] == 720 && rect[5] == LV_HEIGHT)
        {
            for (int i = 0; i < 6; i++) picture_rect[i] = rect[i];
            picture_rect[3] = RECT_Y + ((LV_HEIGHT - height) / 2 & ~1) + picture_shift;
            picture_rect[5] = height;
            p[6] = (uint32_t) picture_rect;
        }
    }
    return ret;
}

/* 1: Canon asks our function */
static int hook_rect(void)
{
    if (MEM(RECT_FUNCS_PTR) == (uint32_t) rect_funcs) return 1;
    if (MEM(RECT_FUNCS_PTR) != RECT_FUNCS || MEM(RECT_FUNCS + RECT_FUNC * 4) != RECT_FUNC_ADDR) return 0;
    for (int i = 0; i < RECT_WORDS; i++) rect_funcs[i] = MEM(RECT_FUNCS + i * 4);
    rect_funcs[RECT_FUNC] = (uint32_t) &picture_rect_hook;
    MEM(RECT_FUNCS_PTR) = (uint32_t) rect_funcs;
    return 1;
}

static int gcd(int a, int b)
{
    while (b) { int t = a % b; a = b; b = t; }
    return a;
}

/* lines of the raw frame that end up in the LiveView picture */
static int preview_lines(void)
{
    return whole_applied ? (int) lv_crop[27] : 1120;
}

/* 1992 columns are 720 pixels wide and three lines are as high as one column is wide */
static int preview_height(void)
{
    int height = (preview_lines() * 720 / (1992 * 3) + 4) & ~7;
    return MIN(height, LV_HEIGHT);
}

static void fill_lv_tables(int choice)
{
    for (int i = 0; i < 16; i++) lv_sizes[0][i] = MEM(LV_SIZES_A + i * 4);
    for (int i = 0; i < 16; i++) lv_sizes[1][i] = MEM(LV_SIZES_B + i * 4);
    for (int i = 0; i < COUNT(lv_crop);  i++) lv_crop[i]  = MEM(LV_CROP  + i * 4);
    for (int i = 0; i < COUNT(lv_rates); i++) lv_rates[i] = MEM(LV_RATES + i * 4);
    for (int i = 0; i < COUNT(lv_ratio); i++) lv_ratio[i] = MEM(LV_RATIO + i * 4);
    for (int i = 0; i < COUNT(path3_table); i++) path3_table[i] = MEM(PATH3_TABLE + i * 4);
    lv_sizes[0][5] = lv_sizes[1][5] = (uint32_t) lv_crop;
    lv_rates[4] = (uint32_t) lv_ratio;
    for (int i = 0; i < COUNT(path1_size); i++) path1_size[i] = MEM(LV_PATH1 + i * 4);
    if (!choice || variant >= COUNT(variants)) return;

    int height = lines[choice] + RAW_BLACK;
    int all = height - 38;              /* from Canon's first line */
    int margin = variants[variant].margin;
    int used = MIN(all - margin, variants[variant].max_lines);
    int crop = used + margin;
    int divide = 4;
    while (360 * divide > used) divide--;
    int h = gcd(360 * divide, used);
    lv_crop[1] = height;
    lv_crop[7] = 38 + ((all - crop) / 2 & ~1);
    lv_crop[9] = crop;
    lv_crop[27] = used;
    lv_sizes[0][1] = lv_sizes[0][3] = used;
    lv_sizes[1][1] = lv_sizes[1][3] = used;
    lv_ratio[3] = lv_ratio[11] = used;
    if (lv_sizes[0][6] == LV_PATH1 && lv_sizes[1][6] == LV_PATH1)   /* the same values, but MJPEG video changes them */
        lv_sizes[0][6] = lv_sizes[1][6] = (uint32_t) path1_size;
    /* 1090 lines, 1% more than the first path's DMA takes, as in the test that worked */
    lv_ratio[6]  = (1090 * 250 + used - 1) / used;
    lv_ratio[7]  = 250;
    /* 8 bit fields; the second path's DMA follows this ratio, so exactly 360 lines */
    lv_ratio[14] = 360 * divide / h;
    lv_ratio[15] = used / h;
    lv_ratio[17] = divide;
    path3_table[0] = 0;
}

/* call only while LiveView is off */
static void redirect_lv_tables(void)
{
    whole_patch = -1;
    int ok = MEM(LV_ENTRY_A) == LV_SIZES_A && MEM(LV_ENTRY_A + 4) == LV_RATES
          && MEM(LV_ENTRY_B) == LV_SIZES_B && MEM(LV_ENTRY_B + 4) == LV_RATES
          && MEM(LV_SIZES_A + 20) == LV_CROP && MEM(LV_SIZES_B + 20) == LV_CROP
          && MEM(LV_RATES + 16) == LV_RATIO
          && MEM(LV_SIZES_A + 4) == 1120 && MEM(LV_SIZES_A + 12) == 1120
          && MEM(LV_SIZES_B + 4) == 1120 && MEM(LV_SIZES_B + 12) == 1120
          && MEM(LV_CROP + 4) == RAW_HEIGHT && MEM(LV_CROP + 28) == 38
          && MEM(LV_CROP + 36) == 1126 && MEM(LV_CROP + 108) == 1120
          && MEM(LV_RATIO + 12) == 1120 && MEM(LV_RATIO + 44) == 1120
          && MEM(LV_RATIO + 24) == 27 && MEM(LV_RATIO + 28) == 28
          && MEM(LV_RATIO + 56) == 9 && MEM(LV_RATIO + 60) == 14
          && MEM(PATH3_PTR) == PATH3_TABLE && MEM(PATH3_TABLE) == 1 && MEM(PATH3_TABLE + 8) == 0xf5000a;
    if (!ok)
    {
        return;
    }
    fill_lv_tables(0);
    const uint32_t addr[5] = { LV_ENTRY_A, LV_ENTRY_A + 4, LV_ENTRY_B, LV_ENTRY_B + 4, PATH3_PTR };
    const uint32_t old[5]  = { LV_SIZES_A, LV_RATES, LV_SIZES_B, LV_RATES, PATH3_TABLE };
    const uint32_t new[5]  = { (uint32_t) lv_sizes[0], (uint32_t) lv_rates, (uint32_t) lv_sizes[1], (uint32_t) lv_rates,
                               (uint32_t) path3_table };
    struct patch patches[5];
    memset(patches, 0, sizeof(patches));
    for (int i = 0; i < 5; i++)
    {
        patches[i].addr = (uint8_t *) addr[i];
        patches[i].old_value = old[i];
        patches[i].new_value = new[i];
        patches[i].size = 4;
        patches[i].description = "crop200d: LiveView crop and ratio";
    }
    int err = apply_patches(patches, 5);
    ok = !err;
    for (int i = 0; i < 5; i++)
        if (MEM(addr[i]) != new[i]) ok = 0;
    if (ok) whole_patch = 1;
}

/* call only while LiveView is off */
static void set_unit_lines(int height)
{
    if (size_patch != 1) return;
    for (int i = 0; i < COUNT(unit_last); i++)
        unit_tables[(unit_last[i].addr + 4 - UNIT_TABLES) / 4] =
            unit_last[i].columns ? ((uint32_t) (height - 1) << 16 | unit_last[i].columns) : (uint32_t) (height - 1);
    engine_sizes[ENGINE_LAST] = (uint32_t) (height - 1) << 16 | 0x20b;
}

/* Canon corrects every line with 4 numbers, R G on even lines and G B on odd ones, from a table of 1164 lines
 * ("HivV"). For taller frames it reads on into the 8 bytes between two tables: a coloured line at 1164 and 2329, and
 * R and B swapped with G from one to the other. RAW video is taken before this step. The addresses of the tables are
 * in a list in RAM: put a longer one there, with the numbers of the same place on the sensor. */
#define LINE_TABLES     0x6044          /* pointer to the list */
#define LINE_FIRST      9               /* 1080p ones in the list, all with the same numbers */
#define LINE_COUNT      5
#define LINE_ID         0x1050000       /* before each table: number, size with these two words */
#define LINE_USED       0x9199c         /* the one LiveView runs with */
static uint32_t *long_table = 0;
static uint32_t line_tables[LINE_COUNT];
static int long_lines = 0;              /* the list points to our table, made for this many lines */

/* only while LiveView is off */
static void set_line_table(int choice)
{
    volatile uint32_t *list = (volatile uint32_t *) MEM(LINE_TABLES);
    if ((uint32_t) list < 0x1000 || (uint32_t) list >= 0x2000000) return;
    list += LINE_FIRST;
    if (long_lines)
    {
        for (int i = 0; i < LINE_COUNT; i++)
            if (list[i] == (uint32_t) UNCACHEABLE(long_table)) list[i] = line_tables[i];
        long_lines = 0;
    }
    if (!choice) return;

    int ok = 1;
    for (int i = 0; i < LINE_COUNT && ok; i++)
    {
        uint32_t table = list[i];
        ok = table > 0x40001000 && table < 0x50000000 && !(table & 3)
          && (MEM(table - 8) & 0xffff0000) == LINE_ID && MEM(table - 4) == RAW_HEIGHT * 8 + 8;
        line_tables[i] = table;
    }
    int height = lines[choice] + RAW_BLACK;
    if (ok && !long_table) long_table = fio_malloc((2420 + RAW_BLACK) * 8);
    if (ok && long_table)
    {
        volatile uint32_t *from = (volatile uint32_t *) line_tables[0];
        volatile uint32_t *to = (volatile uint32_t *) UNCACHEABLE(long_table);
        for (int y = 0; y < height; y++)
        {
            /* Canon's window starts at pair 184 and one line stands for three rows; ours has the same center */
            int source = y < RAW_BLACK ? y : RAW_BLACK + (2 * 1031 - lines[choice] / 2 + y - RAW_BLACK - 2 * 184) / 3;
            source = MIN(source, RAW_HEIGHT - 1);
            if ((source ^ y) & 1) source += source + 1 < RAW_HEIGHT ? 1 : -1;
            to[y * 2] = from[source * 2];
            to[y * 2 + 1] = from[source * 2 + 1];
        }
        for (int i = 0; i < LINE_COUNT; i++) list[i] = (uint32_t) to;
        long_lines = height;
    }
}

/* call only while LiveView is off: Canon reads the crop when it starts and the ratios for every frame */
static void set_whole_frame(int choice)
{
    if (choice && whole_patch == 0) redirect_lv_tables();
    if (whole_patch != 1) return;
    fill_lv_tables(choice);
    int units = choice && variant < COUNT(variants) ? lines[choice] + RAW_BLACK : RAW_HEIGHT;
    set_unit_lines(units);
    set_line_table(variant < COUNT(variants) ? choice : 0);
    whole_applied = choice;
    variant_applied = variant;
    /* Canon only sets this one when the table says 1, and leaves it alone when it says 0 */
    if (!path3_table[0]) MEM(PATH3_ON) = 0;
}

/* the buffer on the display, 0 if it is not the one we know (HDMI, play mode...) */
static uint32_t lv_buffer_shown(void)
{
    uint32_t disp = MEM(DISP_VRAM_PTR);
    if (!disp || MEM(disp + 0x94) != LV_WIDTH || MEM(disp + 0x98) != LV_HEIGHT) return 0;
    uint32_t shown = MEM(disp + 0x90);
    for (int i = 0; i < COUNT(lv_buffers); i++)
        if (shown == lv_buffers[i]) return shown;
    return 0;
}

/* Canon no longer draws below the smaller picture, old pixels would stay there */
static void clear_below_preview(int force)
{
    const uint32_t black = 0x00800080;
    int first = shrink_sizes[SHRINK_HEIGHT] * LV_WIDTH / 2;
    int end = LV_HEIGHT * LV_WIDTH / 2;
    for (int b = 0; b < COUNT(lv_buffers); b++)
    {
        volatile uint32_t *p = (volatile uint32_t *) UNCACHEABLE(lv_buffers[b]);
        int dirty = force;
        for (int i = first + 50; !dirty && i < end; i += LV_WIDTH / 2 * 8 + 37)
            if (p[i] != black) dirty = 1;
        for (int i = first; dirty && i < end; i++)
            p[i] = black;
    }
}

static void update_preview(int usable)
{
    static int force = 0;
    if (shrink_patch != 1) return;

    int on = usable && !preview_refused && lv_buffer_shown();
    uint32_t height = on ? preview_height() : LV_HEIGHT;
    int placed = on && hook_rect();
    if (shrink_sizes[SHRINK_HEIGHT] != height)
    {
        shrink_sizes[SHRINK_HEIGHT] = height;
        force = on ? 5 : 0;
        if (on)
        {
            /* the shown buffer changes with every frame; if it stops, the scaler does not take this ratio */
            int changes = 0;
            uint32_t last = lv_buffer_shown();
            msleep(200);
            for (int i = 0; i < 50 && lv; i++)
            {
                uint32_t now = lv_buffer_shown();
                if (now != last) { changes++; last = now; }
                msleep(20);
            }
            if (changes < 5 && lv)
            {
                shrink_sizes[SHRINK_HEIGHT] = LV_HEIGHT;
                preview_refused = 1;
                on = placed = 0;
            }
        }
    }
    picture_height = placed ? height : 0;
    if (on && !placed && lv_buffer_shown())
    {
        clear_below_preview(force > 0);
        if (force) force--;
    }
}

/* 1: LiveView pictures are coming, 0: not, -1: LiveView was stopped */
static int check_variant(void)
{
    int changes = 0;
    uint32_t last = lv_buffer_shown();
    for (int i = 0; i < 100 && lv; i++)
    {
        uint32_t now = lv_buffer_shown();
        if (now && now != last) changes++;
        last = now;
        msleep(10);
    }
    if (!lv) return -1;
    return changes >= 5;
}

/* Restart LiveView without buttons when a new choice needs it: ML's own pause and resume. */
static int restart_stage = 0;
static int restart_broken = 0;          /* it did not work once, leave it to the user */

static void restart_step(int needed, int on_count, int off_count)
{
    static int started = 0;
    static int tries = 0, not_before = 0;
    if (CANON_RECORDING) not_before = get_ms_clock() + 3000;
    if (restart_stage == 0)
    {
        if (!needed || restart_broken || on_count < 10 || !lv || RECORDING || get_ms_clock() < not_before || gui_menu_shown() || !is_movie_mode()) return;
        started = get_ms_clock();
        PauseLiveView();
        for (int i = 0; i < 20 && lv; i++) msleep(100);
        if (lv)
        {
            /* seen once, reason unknown: LiveView just went on. Try again a little later. */
            tries++;
            ResumeLiveView();
            not_before = get_ms_clock() + 3000;
            if (tries < 3) return;
            restart_broken = 1;
            NotifyBox(5000, "Press MENU, wait, MENU");
            return;
        }
        tries = 0;
        restart_stage = 1;
    }
    else if ((off_count >= 10 && !needed) || get_ms_clock() - started > 4000)
    {
        int ok = ResumeLiveView();
        if (!ok || !lv || needed) restart_broken = 1;
        restart_stage = 0;
        if (restart_broken) NotifyBox(4000, "Press MENU, wait, MENU");
    }
}

/* The sensor must already send the taller frame: DMA must never wait for more than it gets. */
static int set_raw_height(int height)
{
    if (size_patch != 1 || !raw_path_ok()) return 0;
    if (RAW_WIDTH * 14 / 8 * height > RAW_BUFFER_SIZE) return 0;
    frame_sizes[MODE1_HEIGHT] = height;
    msleep(300);
    return MEM(RAW_PATH + 0x3C) == (uint32_t) height;
}

/* How many frames per second reach the last line? If DMA waits for lines that never come, the next frame fills
 * them: then only every other frame completes. */
/* 0: frames are lost, 1: all complete, -1: not finished. The marks must never get into a clip, so stop when recording starts. */
static int measure_lines(int height, int expected)
{
    enum { MARK = 0xA5C35A3C };
    int pitch = raw_pitch();
    if (RECORDING) return -1;
    if (!raw_path_ok() || pitch * height > RAW_BUFFER_SIZE) return 1;
    #define SPOT(y) MEM(UNCACHEABLE(RAW_BUFFER) + (y) * pitch + (pitch / 2 & ~3))

    int bottom = 0;
    SPOT(height - 2) = MARK;
    int t0 = get_ms_clock();
    while (get_ms_clock() - t0 < 1000)
    {
        if (RECORDING || !lv) return -1;
        if (SPOT(height - 2) != MARK) { bottom++; SPOT(height - 2) = MARK; }
        msleep(10);
    }
    return bottom * 5 >= expected * 4;
}

#include "mjpeg.h"

static unsigned int crop200d_vsync(unsigned int ctx)
{
    vsync_count++;
    mj_vsync();
    return 0;
}

static int is_30p(void)
{
    return video_mode_resolution == 0 && video_mode_fps == 30;
}

/* 50 and 60 fps have no room for more lines */
static int video_mode_ok(void)
{
    return is_movie_mode() && video_mode_resolution == 0
        && (video_mode_fps == 24 || video_mode_fps == 25 || video_mode_fps == 30);
}

/* it takes the picture through other tables, where nobody tried a taller frame */
static int digital_is_on(void)
{
    return MEM(DIGITAL_IS + 4) != 0;
}

#include "digital_is.h"

static int is_wanted(void)
{
    return is_choice && !is_refused && !digital_is_on() && video_mode_ok();
}

/* the choice in the menu; 30p has its own */
static int chosen_preset(void)
{
    return is_30p() ? (wanted_30p ? PRESET_30P : 0) : wanted;
}

static int target_preset(void)
{
    return video_mode_ok() && !digital_is_on() && !is_choice && !is_applied ? chosen_preset() : 0;
}

static void show_presets(void);

/* what REC would record, in place of "Mv" in the lower info bar. The width is the one after stretching. */
static void show_mode(void)
{
    const char *label = 0;
    if (applied && mj_raw_on) label = "RAW 5.7K";
    else if (mj_on && !canon_crop && mj_sizes[applied].lines) label = mj_is ? "MJPEG 5.2K" : "MJPEG 5.7K";
    else if (is_applied) label = "Mv IS";
    if (label != lvinfo_mode_label) { lvinfo_mode_label = label; lens_display_set_dirty(); }
}

static unsigned int crop200d_poll(unsigned int ctx)
{
    static int off_count = 0;
    static int on_count = 0;

    /* ML's own menu over LiveView is not play mode, LiveView keeps running behind it */
    int lv_off = !lv || is_play_or_qr_mode();
    off_count = lv_off ? off_count + 1 : 0;
    on_count  = lv_off ? 0 : on_count + 1;

    int target = target_preset();
    show_presets();

    /* never leave a tall frame for a shorter readout; Canon's height until the sensor runs in our mode */
    if (size_patch == 1 && (lv_off || MEM(DRIVE_STATE + 4) != 3))
        frame_sizes[MODE1_HEIGHT] = RAW_HEIGHT;

    if (mj_state != MJ_IDLE) return 0;  /* it stops by itself when LiveView does */
    mj_raw_on = menu_get_value_from_script("Movie", "RAW video") == 1;
    show_mode();

    /* saved settings: first let LiveView start once as Canon wants it */
    static int lv_was_on = 0;
    if (on_count >= 10) lv_was_on = 1;
    if (!lv_was_on) return 0;

    /* the crop tables must be Canon's before digital IS starts */
    int is_on = is_wanted() && !applied && !whole_applied;
    if ((is_on != is_applied || is_lost) && off_count >= 8)
    {
        switch_is(is_on);
        is_lost = 0;
    }

    /* Canon writes its own setting (off) again now and then, probably when the switch on the lens is moved */
    static int losses = 0;
    if (is_applied && !is_lost && on_count >= 10 && MEM(LV_CONTROL_PTR) == LV_CONTROL
        && MEM(LV_STATE_MOVIE + STATE_IS) == 0)
    {
        is_lost = 1;
        losses = on_count < 50 ? losses + 1 : 1;
        if (losses >= 3) is_refused = 1;    /* do not restart LiveView for ever */
        if (is_choice) NotifyBox(3000, is_refused ? "Digital IS does not stay on" : "Digital IS stopped, restarting");
    }

    if (!is_applied || !is_choice) use_vectors(0);
    else if (on_count >= 20 && is_frames) use_vectors(1);

    if (target != applied && off_count >= 2 && !refused)
    {
        /* a running LiveView gets part of these lists every frame, so never change them then */
        if (target && size_patch == 0) redirect_size_tables();
        if (target && shrink_patch == 0) redirect_shrink_table();
        int ok = write_sleep_line(applied, target);
        if (ok && !write_words(applied, target))
        {
            ok = 0;
            write_sleep_line(target, applied);
        }
        if (ok)
        {
            applied = target;
            if (size_patch == 1)
                engine_sizes[ENGINE_BEFORE + MODE1_HEIGHT] = target ? lines[target] + RAW_BLACK : RAW_HEIGHT;
            check_pending = 1;
            height_refused = 0;
            preview_refused = 0;
            variant = 0;
            variant_ok = 0;
        }
        else refused = 1;
    }

    /* after the sensor lists: these tables must never ask for more lines than the sensor sends */
    static int last_canon_crop = 0;
    if (canon_crop != last_canon_crop)
    {
        last_canon_crop = canon_crop;
        if (!variant_ok) variant = 0;
    }
    int whole = applied && !canon_crop && variant < COUNT(variants) ? applied : 0;
    /* a little later than the lists: Canon must be done with stopping the third path */
    if (off_count >= 6 && (whole != whole_applied || (whole && variant != variant_applied)) && whole_patch >= 0)
    {
        set_whole_frame(whole);
        preview_refused = 0;
        check_pending = 1;
    }

    int needed = is_wanted() != is_applied || is_lost || (!refused && (target != applied
        || (whole_patch >= 0 && (whole != whole_applied || (whole && variant != variant_applied)))));
    restart_step(needed, on_count, off_count);

    if (needed)                         /* nothing to measure before the restart */
    {
        mj_ready = 0;
        return 0;
    }

    if (whole_applied && !variant_ok && on_count >= 31 && !RECORDING)
    {
        int ok = check_variant();
        if (ok == 1) variant_ok = 1;
        else if (ok == 0)
        {
            variant++;                  /* the next poll restarts LiveView with it */
            return 0;
        }
    }

    update_preview(applied && on_count >= 3 && MEM(DRIVE_STATE + 4) == 3);

    mj_ready = mj_sizes[whole_applied].lines && variant_ok && !check_pending && !height_refused && on_count >= 30
        && MEM(DRIVE_STATE + 4) == 3 && mj_on && !mj_raw_on;

    /* the lists were changed while LiveView was off, so it runs with them now */
    if (applied && on_count >= 5 && !RECORDING && !height_refused
        && raw_path_ok() && MEM(RAW_PATH + 0x3C) == RAW_HEIGHT)
    {
        int height = lines[applied] + RAW_BLACK;
        int ok = set_raw_height(height);
        if (!ok)
        {
            /* once is enough, no retries until the next change in the menu */
            if (size_patch == 1) frame_sizes[MODE1_HEIGHT] = RAW_HEIGHT;
            height_refused = 1;
        }
    }

    if (check_pending && on_count >= 20 && !RECORDING && (!whole_applied || variant_ok))
    {
        check_pending = 0;
        int v0 = vsync_count;
        msleep(1000);
        int vsyncs = vsync_count - v0;
        int height = MEM(RAW_PATH + 0x3C);
        int complete = measure_lines(height, vsyncs);
        if (complete < 0) check_pending = 1;      /* again after the clip */
        if (complete == 1 && applied && height != RAW_HEIGHT)
        {
            NotifyBox(2000, "%s ready", preset_names[applied]);
        }
        if (complete == 0 && height != RAW_HEIGHT && size_patch == 1)
        {
            /* DMA waits for lines that never come. LiveView froze when left like this. The taller input window
             * also leaves the picture rolling sideways, in clips too, so LiveView restarts with Canon's lists. */
            frame_sizes[MODE1_HEIGHT] = RAW_HEIGHT;
            height_refused = 1;
            if (is_30p()) wanted_30p = 0; else wanted = 0;
            NotifyBox(4000, "Crop mode failed, now OFF");
        }
    }
    return 0;
}

static unsigned int crop200d_raw_info(unsigned int ctx)
{
    if (applied && lv && MEM(DRIVE_STATE + 4) == 3)
    {
        raw_capture_info.binning_y = 1;
        raw_capture_info.skipping_y = 0;
    }
    return 0;
}

/* problems first, then what happens next, then hints for RAW video */
static void set_warnings(struct menu_entry * entry, struct menu_display_info * info)
{
    int restart = !refused && (target_preset() != applied
        || (whole_patch >= 0 && variant < COUNT(variants) && (applied && !canon_crop ? applied : 0) != whole_applied));

    if (refused)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Unexpected sensor settings, nothing changed. Restart the camera.");
    else if (!video_mode_ok())
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Set 1920x1080 at 24, 25 or 30 fps in Canon's menu.");
    else if (digital_is_on())
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Turn off Movie digital IS in Canon's menu.");
    else if (restart)
        MENU_SET_WARNING(MENU_WARN_ADVICE, restart_broken ? "Open Canon's menu, wait 2 seconds, close it."
            : "LiveView restarts when you close this menu.");
    else if (height_refused)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Did not work, do not record. Select OFF and try again.");
    else if (applied && lv && MEM(DRIVE_STATE + 4) != 3)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Turn off zoom.");
    else if (applied && !mj_on && menu_get_value_from_script("Movie", "RAW video") != 1)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Turn on RAW video or MJPEG video to record.");
}

static MENU_UPDATE_FUNC(crop_mode_update)
{
    int preset = chosen_preset();
    MENU_SET_VALUE("%s", preset_names[preset]);
    MENU_SET_ENABLED(preset != 0);
    if (preset) MENU_SET_HELP("%s: record 1920x%d, stretch to 5760x%d in post.", preset_names[preset], lines[preset] + 2, lines[preset] + 2);
    set_warnings(entry, info);
}

static MENU_UPDATE_FUNC(preset_update)
{
    set_warnings(entry, info);
}

static MENU_UPDATE_FUNC(preview_update)
{
    if (applied && (shrink_patch < 0 || preview_refused))
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "LiveView stays stretched. Recording is not affected.");
    else if (applied && !canon_crop && (whole_patch < 0 || variant >= COUNT(variants)))
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Whole frame did not work, showing Canon's crop.");
    else if (whole_applied && variant_ok && preview_lines() < lines[applied] - 60)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Showing %d lines from the middle of the frame.", preview_lines());
    else if (chosen_preset())
        set_warnings(entry, info);
}

static MENU_UPDATE_FUNC(is_update)
{
    if (is_refused || is_patch < 0)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Unexpected values, nothing changed. Restart the camera.");
    else if (is_choice && !video_mode_ok())
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Set 1920x1080 at 24, 25 or 30 fps in Canon's menu.");
    else if (is_wanted() != is_applied || is_lost)
        MENU_SET_WARNING(MENU_WARN_ADVICE, restart_broken ? "Open Canon's menu, wait 2 seconds, close it."
            : "LiveView restarts when you close this menu.");
    else if (is_choice)
        MENU_SET_WARNING(MENU_WARN_ADVICE, "Crop mode and MJPEG video are off meanwhile.");
}

static MENU_UPDATE_FUNC(mj_update)
{
    if (!mj_on) return;
    if (menu_get_value_from_script("Movie", "RAW video") == 1)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Turn off RAW video first.");
    else if (is_30p())
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Not at 30 fps yet, set 24 or 25 fps in Canon's menu.");
    else if (!chosen_preset() || canon_crop)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Needs a preset and LiveView: Whole frame.");
    else set_warnings(entry, info);
}

static struct menu_entry crop200d_menu[] =
{
    {
        .name       = "Crop mode",
        .select     = menu_open_submenu,
        .update     = crop_mode_update,
        .depends_on = DEP_MOVIE_MODE,
        .help       = "Higher resolution for RAW video. Needs 1080p at 24, 25 or 30 fps.",
        .help2      = "Also for MJPEG video. The settings are saved.",
        .children   = (struct menu_entry[]) {
            {
                .name    = "Preset",
                .priv    = &wanted,
                .max     = 2,
                .update  = preset_update,
                .choices = preset_names,
                .help    = "1x3: full sensor width, every line. Stretch 3x horizontally in post.",
                .help2   = "Canon's normal 1080p.\n"
                           "1920x2422, 5760x2422 (2.38:1) in post. Best quality.\n"
                           "1920x2002, 5760x2002 (2.88:1) in post. Longer clips.\n",
                .depends_on = DEP_MOVIE_MODE,
            },
            {
                .name    = "Preset (30p)",
                .priv    = &wanted_30p,
                .max     = 1,
                .update  = preset_update,
                .choices = CHOICES("OFF", "1x3 2160p"),
                .help    = "1x3: full sensor width, every line. Stretch 3x horizontally in post.",
                .help2   = "Canon's normal 1080p.\n"
                           "1920x2162, 5760x2162 (2.66:1) in post. For 30 fps.\n",
                .depends_on = DEP_MOVIE_MODE,
                .shidden = 1,
            },
            {
                .name    = "LiveView",
                .priv    = &canon_crop,
                .max     = 1,
                .update  = preview_update,
                .choices = CHOICES("Whole frame", "Canon's crop"),
                .help    = "What LiveView shows. Does not change the recording.",
                .help2   = "The whole frame, with correct proportions.\n"
                           "Only the upper part of the frame, with correct proportions.\n",
                .depends_on = DEP_MOVIE_MODE,
            },
            {
                .name    = "MJPEG video",
                .priv    = &mj_on,
                .max     = 1,
                .update  = mj_update,
                .choices = CHOICES("OFF", "ON"),
                .help    = "REC records 1920x2280 or 1920x1872, shown 5760 wide.",
                .help2   = "REC works as usual.\n"
                           "REC starts and stops. The clip is a MOV file next to your photos.\n",
                .depends_on = DEP_MOVIE_MODE,
            },
            {
                .name    = "MJPEG digital IS",
                .priv    = &mj_is,
                .max     = 1,
                .choices = CHOICES("OFF", "ON"),
                .help    = "Moves every frame against the shake of your hands. OFF on a tripod.",
                .help2   = "Records the whole picture.\n"
                           "Records a part, shown 5184 wide. Not visible in LiveView.\n",
                .depends_on = DEP_MOVIE_MODE,
            },
            {
                .name    = "MJPEG sound",
                .priv    = &mj_sound,
                .max     = 1,
                .choices = CHOICES("OFF", "ON"),
                .help    = "Microphone, 48 kHz stereo. Level: Canon's sound recording menu.",
                .depends_on = DEP_MOVIE_MODE,
            },
            {
                .name    = "MJPEG quality",
                .priv    = &mj_quality,
                .max     = 2,
                .choices = CHOICES("High", "Normal", "Small"),
                .help    = "Lower it if the clip stops with \"Card too slow\".",
                .help2   = "About 25 MB/s.\n"
                           "About 15 MB/s.\n"
                           "About 10 MB/s.\n",
                .depends_on = DEP_MOVIE_MODE,
            },
            MENU_EOL,
        },
    },
    {
        .name       = "Digital IS",
        .priv       = &is_choice,
        .max        = 1,
        .update     = is_update,
        .choices    = CHOICES("OFF", "ON"),
        .help       = "For MP4 clips. MJPEG video has its own in Crop mode.",
        .help2      = "Canon's normal LiveView.\n"
                      "Moves every frame against the shake of your hands. OFF on a tripod.\n",
        .depends_on = DEP_MOVIE_MODE,
    },
};

/* only the list for the current frame rate is in the menu */
static void show_presets(void)
{
    crop200d_menu[0].children[0].shidden = is_30p();
    crop200d_menu[0].children[1].shidden = !is_30p();
}

static unsigned int crop200d_init()
{
    if (!is_camera("200D", "1.0.1")) return 1;
    wanted = COERCE(wanted, 0, 2);
    wanted_30p = COERCE(wanted_30p, 0, 1);
    mj_quality = COERCE(mj_quality, 0, COUNT(mj_qualities) - 1);
    menu_add("Movie", crop200d_menu, COUNT(crop200d_menu));
    lvinfo_add_item(&mj_info);
    return 0;
}

static unsigned int crop200d_deinit()
{
    if (MEM(RECT_FUNCS_PTR) == (uint32_t) rect_funcs) MEM(RECT_FUNCS_PTR) = RECT_FUNCS;
    return 0;
}

MODULE_INFO_START()
    MODULE_INIT(crop200d_init)
    MODULE_DEINIT(crop200d_deinit)
MODULE_INFO_END()

MODULE_CONFIGS_START()
    MODULE_CONFIG(wanted)
    MODULE_CONFIG(wanted_30p)
    MODULE_CONFIG(canon_crop)
    MODULE_CONFIG(mj_on)
    MODULE_CONFIG(mj_is)
    MODULE_CONFIG(mj_quality)
    MODULE_CONFIG(mj_sound)
    MODULE_CONFIG(is_choice)
MODULE_CONFIGS_END()

MODULE_CBRS_START()
    MODULE_CBR(CBR_SHOOT_TASK, crop200d_poll, CTX_SHOOT_TASK)
    MODULE_CBR(CBR_VSYNC, crop200d_vsync, 0)
    MODULE_CBR(CBR_KEYPRESS, mj_keypress, 0)
    MODULE_CBR(CBR_RAW_INFO_UPDATE, crop200d_raw_info, 0)
MODULE_CBRS_END()
