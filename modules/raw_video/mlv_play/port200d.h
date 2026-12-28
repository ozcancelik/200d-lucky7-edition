/* What the player needs on the 200D (1.0.1) in place of the 5D3's LiveView buffer and decoder.
 *
 * The 200D shows a 32-bit picture that Canon's GUI, ML and this player share. The player draws into a YUV picture and
 * ML's 8-bit bitmap as on other cameras. pl_present gives the first to the display hardware, which shows it below the GUI,
 * and the second to the GUI; without the hardware it puts both together. LiveView has to be off, it holds the decoders. ML's menu stays open behind
 * the player, so that neither Canon nor ML draws on the screen. */
#include <powersave.h>
#include <exmem.h>
#include "decode.h"

extern void dcache_clean_inval(uint32_t address, uint32_t size);
extern int menu_redraw_blocked;
extern uint32_t indexed2rgb(uint8_t color);

#define PL_W 720
#define PL_H 480

static struct vram_info pl_vram = { 0, PL_W, PL_W * 2, PL_H };
static uint8_t *pl_memory = 0;
static uint32_t *pl_screen = 0;
static struct semaphore *pl_sem = 0;            /* the screen */
static struct semaphore *pl_yuv_sem = 0;        /* the decoded JPEG */
static volatile int pl_starting = 0;            /* LiveView is being stopped, keys must not reach Canon */
static volatile int pl_run = 0, pl_alive = 0;
static volatile int pl_hold = 0;                /* someone is drawing several things that belong together */
static volatile int pl_dirty = 0, pl_first = 0, pl_last = 0;    /* drawn since the last pl_present: first, last time */
static volatile int pl_shown = 0;               /* time of the last pl_present */
static int pl_lv = 0;                           /* LiveView was on before */
static uint32_t pl_colors[256];

static void pl_touch(void)
{
    pl_last = get_ms_clock();
    if (!pl_dirty) pl_first = pl_last;
    pl_dirty = 1;
}

static inline int pl_byte(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* U Y V Y with signed U and V to two pixels (BT.601, full range) */
static inline void pl_yuv(uint32_t w, uint32_t *out)
{
    int u = (int8_t) w, v = (int8_t) (w >> 16), y = w >> 8 & 255, y2 = w >> 24;
    int r = v * 359 >> 8, g = (u * 88 + v * 183) >> 8, b = u * 454 >> 8;
    out[0] = 0xff000000 | pl_byte(y + r) << 16 | pl_byte(y - g) << 8 | pl_byte(y + b);
    out[1] = 0xff000000 | pl_byte(y2 + r) << 16 | pl_byte(y2 - g) << 8 | pl_byte(y2 + b);
}

/* one line of the screen: the picture, and on top of it what is not transparent in the bitmap */
__attribute__((optimize("O2")))
static void pl_line(const uint32_t *yuv, const uint32_t *text, const uint32_t *colors, uint32_t *out)
{
    for (int x = 0; x < PL_W; x += 4, yuv += 2, text++, out += 4)
    {
        uint32_t four = *text;
        const uint8_t *color = (const uint8_t *) text;
        if (four && color[0] && color[1] && color[2] && color[3] && color[0] != COLOR_BG && color[1] != COLOR_BG
            && color[2] != COLOR_BG && color[3] != COLOR_BG)
        {
            for (int i = 0; i < 4; i++) out[i] = colors[color[i]];
            continue;
        }
        if (yuv[0] | yuv[1]) { pl_yuv(yuv[0], out); pl_yuv(yuv[1], out + 2); }
        else out[0] = out[1] = out[2] = out[3] = 0xff000000;
        if (!four) continue;
        for (int i = 0; i < 4; i++)
        {
            if (color[i] == COLOR_BG) out[i] = 0xff000000 | (out[i] >> 2 & 0x3f3f3f);       /* a dark glass */
            else if (color[i]) out[i] = colors[color[i]];
        }
    }
}

/* Canon's picture layer below the GUI: 15 words describe what it shows. Its colours have an offset of 128, in our
 * pictures they are signed. Canon's functions are in doc/200D.md */
#define HW_DISPLAY          (*(volatile uint32_t *) 0x7b64)     /* +36: who hides the picture, +0x88: the 15 words */
#define HW_CHECK            ((int (*)(const uint32_t *)) 0xe048f705)            /* 0: valid */
#define HW_SET              ((int (*)(uint32_t *)) 0xe048f7ad)
#define HW_UPDATE           ((int (*)(int, void (*)(void *), void *)) 0xe048f833)
#define HW_HIDE             ((int (*)(uint32_t)) 0xe048fb09)
#define HW_UNHIDE           ((int (*)(uint32_t)) 0xe048fb71)
#define HW_W                736                 /* whole blocks of 32 pixels in memory */
#define HW_SIGN             0x00800080
#define HW_SIZE             (HW_W * PL_H * 2)

static struct
{
    int on, back, pending, redraw;
    uint8_t *memory, *text, *picture[2];
    uint32_t before[15], hidden;
} hw;
static struct semaphore *hw_sem = 0;
static volatile int pl_mov = 0;                 /* a MOV gives its pictures to the display itself */

static void hw_done(void *unused) { give_semaphore(hw_sem); }

/* the other picture is on the screen by now */
static void hw_wait(void)
{
    if (hw.pending && take_semaphore(hw_sem, 200))
        hw.on = 0;                              /* too late: pl_present does it without */
    hw.pending = 0;
}

static int hw_show(uint32_t *picture)
{
    hw_wait();
    while (take_semaphore(hw_sem, 1) == 0);
    int error = HW_SET(picture);
    if (!error) error = HW_UPDATE(picture[1], hw_done, 0);
    if (error) hw.on = 0;
    hw.pending = !error;
    return !error;
}

/* where the next picture goes, HW_W pixels per line */
static uint8_t *hw_next(void)
{
    hw_wait();
    return hw.picture[hw.back];
}

static void hw_flip(void)
{
    uint8_t *p = hw.picture[hw.back];
    dcache_clean_inval((uint32_t) p, HW_SIZE);
    /* below the GUI, on the LCD; size in memory; from; to; size; colours and range as Canon has them; not magnified */
    uint32_t picture[15] = { 1, 1, (uint32_t) UNCACHEABLE(p), HW_W, PL_H, 0, 0, 0, 0, PL_W, PL_H, hw.before[11], hw.before[12], 0, 0 };
    if (!lv && hw_show(picture)) hw.back ^= 1;
}

static void hw_open(void)
{
    memset(&hw, 0, sizeof(hw));
    if (!hw_sem) hw_sem = create_named_semaphore("mlv_play_hw", SEM_CREATE_LOCKED);
    if (!hw_sem || !HW_DISPLAY) return;
    memcpy(hw.before, (void *) (HW_DISPLAY + 0x88), sizeof(hw.before));
    if (HW_CHECK(hw.before)) return;
    int size = HW_SIZE * 2 + PL_W * PL_H + 256;
    hw.memory = fio_malloc(size);
    if (!hw.memory) return;
    dcache_clean_inval((uint32_t) CACHEABLE(hw.memory) & ~31, size + 32);
    hw.picture[0] = (uint8_t *) (((uint32_t) CACHEABLE(hw.memory) + 255) & ~255);
    hw.picture[1] = hw.picture[0] + HW_SIZE;
    hw.text = hw.picture[1] + HW_SIZE;
    hw.hidden = *(volatile uint32_t *) (HW_DISPLAY + 36);
    if (hw.hidden) HW_UNHIDE(hw.hidden);
    hw.redraw = 1;
    hw.on = 1;
}

/* the display shows again what it did before */
static void hw_close(void)
{
    if (!hw.memory) return;
    hw.on = 0;
    int good = lv;
    if (!lv)
    {
        good = hw_show(hw.before);
        hw_wait();
        if (hw.hidden) HW_HIDE(hw.hidden);
        msleep(50);
    }
    if (!good) return;                          /* it may still read that memory */
    dcache_clean_inval((uint32_t) CACHEABLE(hw.memory) & ~31, HW_SIZE * 2 + PL_W * PL_H + 288);
    fio_free(hw.memory);
    hw.memory = 0;
}

__attribute__((optimize("O2")))
static void hw_copy(const uint32_t *in, uint32_t *out)
{
    for (int y = 0; y < PL_H; y++, out += (HW_W - PL_W) / 2)
    {
        for (int x = 0; x < PL_W / 2; x += 8, in += 8, out += 8)
        {
            uint32_t a = in[0], b = in[1], c = in[2], d = in[3];
            out[0] = a ^ HW_SIGN; out[1] = b ^ HW_SIGN; out[2] = c ^ HW_SIGN; out[3] = d ^ HW_SIGN;
            a = in[4]; b = in[5]; c = in[6]; d = in[7];
            out[4] = a ^ HW_SIGN; out[5] = b ^ HW_SIGN; out[6] = c ^ HW_SIGN; out[7] = d ^ HW_SIGN;
        }
    }
}

/* the lines of the bitmap that have changed */
__attribute__((optimize("O2")))
static void hw_text(void)
{
    const uint8_t *bitmap = bmp_vram();
    int first = -1, last = 0;
    for (int y = 0; y < PL_H; y++)
    {
        const uint32_t *text = (const uint32_t *) (bitmap + y * BMPPITCH);
        uint32_t *old = (uint32_t *) (hw.text + y * PL_W), *out = pl_screen + y * BMPPITCH;
        if (!hw.redraw && !memcmp(text, old, PL_W)) continue;
        if (first < 0) first = y;
        last = y;
        for (int x = 0; x < PL_W / 4; x++, out += 4)
        {
            uint32_t four = old[x] = text[x];
            if (!four) { out[0] = out[1] = out[2] = out[3] = 0; continue; }
            for (int i = 0; i < 4; i++, four >>= 8)
            {
                int color = four & 255;
                out[i] = !color ? 0 : color == COLOR_BG ? 0xc0000000 : pl_colors[color];       /* a dark glass */
            }
        }
    }
    hw.redraw = 0;
    if (first >= 0) screen_show(first, last + 1);
}

static void pl_present(void)
{
    if (!pl_screen || !pl_sem) return;
    take_semaphore(pl_sem, 0);
    if (pl_screen && hw.on)
    {
        pl_dirty = 0;
        if (!pl_mov)
        {
            hw_copy((const uint32_t *) pl_vram.vram, (uint32_t *) hw_next());
            hw_flip();
        }
        hw_text();
        pl_shown = get_ms_clock();
    }
    else if (pl_screen)
    {
        pl_dirty = 0;
        const uint8_t *text = bmp_vram();
        for (int y = 0; y < PL_H; y++)
        {
            const uint8_t *yuv = pl_vram.vram + y * PL_W * 2, *t = text + y * BMPPITCH;
            uint32_t *out = pl_screen + y * BMPPITCH;
            /* black bars, and RAW clips have every line twice */
            if (y && !memcmp(yuv, yuv - PL_W * 2, PL_W * 2) && !memcmp(t, t - BMPPITCH, PL_W)) memcpy(out, out - BMPPITCH, PL_W * 4);
            else pl_line((const uint32_t *) yuv, (const uint32_t *) t, pl_colors, out);
        }
        screen_show(0, PL_H);
    }
    give_semaphore(pl_sem);
}

/* shows what was drawn outside of the video: gallery, buttons, messages */
static void pl_present_task(void *unused)
{
    int awake = get_ms_clock();
    while (pl_run)
    {
        int now = get_ms_clock();
        if (now - awake > 10000)                /* the camera must not turn off meanwhile */
        {
            awake = now;
            powersave_prolong();
        }
        /* wait for the end of what is being drawn, but not for long */
        if (pl_mov && hw.on && now - pl_shown < 150) { }        /* every frame has a new number */
        else if (pl_dirty && !pl_hold && (now - pl_last >= 20 || now - pl_first >= 150)) pl_present();
        msleep(10);
    }
    pl_alive = 0;
}

static struct vram_info *pl_get_vram(void) { return &pl_vram; }

static void pl_clear(void)
{
    if (pl_vram.vram) memset(pl_vram.vram, 0, PL_W * PL_H * 2);
    pl_touch();
}

static void pl_draw_to_idle(int on)
{
    pl_hold = on;
    pl_touch();
}

/* memory that the card or a decoder writes to must not be in the cache */
static void *pl_fio_malloc(uint32_t size)
{
    void *p = fio_malloc(size);
    if (p) dcache_clean_inval((uint32_t) CACHEABLE(p) & ~31, size + 32);
    return p;
}

static const char *pl_open(void)
{
    pl_lv = 0;
    for (int i = 0; i < 30 && gui_menu_shown(); i++) msleep(100);
    if (RECORDING || gui_menu_shown() || !dec_init()) return "Not possible now";
    if (!pl_sem) pl_sem = create_named_semaphore("mlv_play_screen", 1);
    if (!pl_yuv_sem) pl_yuv_sem = create_named_semaphore("mlv_play_yuv", 1);
    if (!pl_sem || !pl_yuv_sem) return "Not enough memory";
    for (int i = 0; i < 256; i++) pl_colors[i] = indexed2rgb(i) | 0xff000000;
    pl_hold = 0;

    pl_lv = lv;
    if (lv)
    {
        msleep(300);
        PauseLiveView();
        for (int i = 0; i < 30 && lv; i++) msleep(100);
        if (lv) return "LiveView did not stop";
        msleep(500);
    }
    gui_open_menu();
    for (int i = 0; i < 30 && !gui_menu_shown(); i++) msleep(100);
    if (!gui_menu_shown()) return "Could not open the player";
    menu_redraw_blocked = 1;
    msleep(700);                                /* Canon's dialog and our menu are drawn by then */
    /* mlv_lite has all the memory while LiveView is on, and gives it back some time later */
    for (int i = 0; i < 30 && !pl_memory; i++)
    {
        pl_memory = pl_fio_malloc(PL_W * PL_H * 2 + 64);
        if (!pl_memory) msleep(100);
    }
    if (!pl_memory) return "Not enough memory for the player";
    pl_vram.vram = (uint8_t *) (((uint32_t) CACHEABLE(pl_memory) + 31) & ~31);
    pl_clear();
    pl_screen = screen_take(1);
    if (pl_screen) pl_screen = CACHEABLE(pl_screen);        /* screen_show writes it back */
    clrscr();
    if (!pl_screen) return "Could not open the player";
    pl_mov = 0;
    hw_open();
    pl_run = pl_alive = 1;
    task_create("mlv_play_screen", 0x1d, 0x2000, pl_present_task, 0);
    return 0;
}

/* the player's other tasks have ended */
static void pl_close(void)
{
    pl_run = 0;
    for (int i = 0; i < 20 && pl_alive; i++) msleep(50);
    if (pl_screen)
    {
        take_semaphore(pl_sem, 0);
        for (int y = 0; y < PL_H; y++) memset(pl_screen + y * BMPPITCH, 0, PL_W * 4);
        screen_show(0, PL_H);
        screen_take(0);
        pl_screen = 0;
        hw_close();
        give_semaphore(pl_sem);
    }
    if (pl_memory && !pl_alive)
    {
        pl_vram.vram = 0;
        dcache_clean_inval((uint32_t) CACHEABLE(pl_memory) & ~31, PL_W * PL_H * 2 + 96);
        fio_free(pl_memory);
        pl_memory = 0;
    }
    menu_redraw_blocked = 0;
    gui_stop_menu();
    if (!pl_lv) return;
    for (int i = 0; i < 30 && (gui_menu_shown() || is_play_or_qr_mode()); i++) msleep(100);
    /* Canon may start it by itself. ML has forgotten the pause since Canon's dialog changed. */
    for (int i = 0; i < 15 && !lv; i++) msleep(100);
    if (!lv) lv_paused = 1;
    ResumeLiveView();
}

/* the decoders are Canon's too, give them some time */
static int pl_decoder_free(int jpeg)
{
    for (int i = 0; i < 30; i++)
    {
        if (dec_free(jpeg)) return 1;
        msleep(100);
    }
    return 0;
}

#define PL_ALIGN(p) ((void *) (((uint32_t) (p) + 63) & ~63))

static int pl_decode_raw(void *in, int size, void *out, int width, int height, int bpp)
{
    if ((bpp != 10 && bpp != 12 && bpp != 14) || size < 256 || width > 5760 || height > 4000) return 0;
    /* a damaged clip can have anything here: the decoder only gets a lossless JPEG of the right size */
    const uint8_t *j = UNCACHEABLE(in);
    int at = 2;
    if (j[0] != 0xff || j[1] != 0xd8) return 0;
    while (j[at] == 0xff && j[at + 1] != 0xc3)
    {
        at += 2 + (j[at + 2] << 8 | j[at + 3]);
        if (at > 200) return 0;
    }
    if (j[at] != 0xff || j[at + 4] != 14 || (j[at + 5] << 8 | j[at + 6]) != height || (j[at + 7] << 8 | j[at + 8]) * j[at + 9] != width) return 0;
    return pl_decoder_free(0) && dec_raw(in, size, out, width, height, bpp);
}

#undef  fio_malloc
#define fio_malloc                  pl_fio_malloc
#define get_yuv422_vram             pl_get_vram
#define vram_clear_lv               pl_clear
#define yuv422_buffer_check()       ((void) 0)
#define bmp_draw_to_idle            pl_draw_to_idle
#define bmp_idle_copy(...)          ((void) 0)
#define bmp_fill(...)               (bmp_fill(__VA_ARGS__), pl_touch())
#define bmp_printf(...)             (bmp_printf(__VA_ARGS__), pl_touch())
#define bmp_draw_scaled_ex(...)     (bmp_draw_scaled_ex(__VA_ARGS__), pl_touch())
#define clrscr()                    (clrscr(), pl_touch())
