/* MJPEG video: Canon's own JPEG encoder on frames of the first LiveView path, written to a MOV file.
 *
 * That path writes 1920x1080 only because of a table (lines), a ratio, and the size of its buffers. The table and the
 * ratio are read for every frame and are RAM copies already; the four buffers are listed in a structure in RAM.
 * So: give it four larger buffers, then raise the number of lines. What Canon makes from the picture (LiveView, H.264)
 * has its own size table and keeps using the first 1080 lines.
 * Everything goes back after the clip. Canon lists its own buffers again whenever LiveView starts, so the number of
 * lines must be 1080 again before that happens. See doc/200D.md.
 *
 * Two tasks: one waits for finished frames and encodes them, the other prepares everything and writes to the card.
 *
 * Digital IS: only a part of the picture is encoded, and that part follows the shake. A third task measures how far each
 * frame moved (motion.h). The encoder stays one frame behind, so that the motion of the next frame is known too. */
#include "motion.h"
#include "sound.h"
#include "lvinfo.h"
#define MJ_BUFFERS      0x91c9c         /* one structure per kind of buffer */
#define MJ_KIND         3               /* output of the first path, input of everything after it */
#define MJ_MAGIC        0xe00acc50      /* pointer to the first word of a valid structure */
#define MJ_COUNT        4
#define MJ_PITCH        1976            /* pixels */
#define MJ_LINES        2280            /* at most, see mj_sizes */
#define MJ_FRAME_MAX    (MJ_LINES * MJ_PITCH * 2)
#define MJ_OUT_MAX      (2 * 1024 * 1024)       /* for one JPEG; the largest so far was 1.1 MB */
#define MJ_PART_MAX     (10 * 1024 * 1024)
#define MJ_WRITE_MAX    (8 * 1024 * 1024)
#define MJ_CLIP_MAX     12000           /* frames, 8 minutes */
#define MJ_FILE_MAX     0xF0000000u
#define MJ_QUEUE        256
#define MJ_LEFT         28              /* first pixel of the picture in a line */
#define MJ_SIGNED       1               /* how Canon encodes LiveView pictures (e00bdc9a). 4, for photos, gave wrong colours */

static volatile int mj_done, mj_size, mj_error;
static volatile uint32_t mj_done_us;
static struct semaphore *mj_sem = 0;
static uint32_t mj_new[MJ_COUNT], mj_old[MJ_COUNT];

enum { MJ_IDLE, MJ_STARTING, MJ_RECORDING, MJ_STOPPING };
static volatile int mj_state = MJ_IDLE;
static volatile int mj_stop = 0;        /* recording ends */
static const char * volatile mj_reason;
/* menu */
static CONFIG_INT("crop200d.mjpeg", mj_on, 0);
static CONFIG_INT("crop200d.mjpeg.is", mj_is, 0);
static CONFIG_INT("crop200d.mjpeg.quality", mj_quality, 1);
static CONFIG_INT("crop200d.mjpeg.sound", mj_sound, 1);
static int mj_ready = 0;                /* worked out by the poll */
static int mj_raw_on = 0;               /* RAW video is on: REC belongs to it */
static const uint16_t mj_qualities[] = { 100, 220, 400 };

struct mj_frame { uint32_t number, size, offset; };
static struct mj_frame *mj_frames;
static volatile int mj_count;           /* frames encoded */
static volatile int mj_written;         /* frames on the card */
static volatile int mj_skipped;
static uint32_t mj_queue[MJ_QUEUE];     /* where the JPEGs are; frame number modulo MJ_QUEUE */
/* memory for the JPEGs. Each part is filled from the start, and again when all of it is on the card. */
static struct { uint32_t from, to; volatile int waiting; } mj_parts[16];
static int mj_part_count;
static uint8_t mj_queue_part[MJ_QUEUE];
static volatile int mj_encoder_runs;

/* the part of the picture that is encoded; multiples of 16 x 8 */
#define MJ_IS_WIDTH     1728
#define MJ_IS_X         ((1920 - MJ_IS_WIDTH) / 2)          /* room to each side */
/* Lines for each preset, 0: not with this one. LiveView uses 2370 of 2420p and 1950 of 2000p; 1920 / 1992 of that, as for
 * the columns. Second number: with digital IS. 30p was not tried yet: a frame has to be encoded in 33 ms there. */
static const struct { int lines, is_lines; } mj_sizes[] = { { 0, 0 }, { 2280, 2048 }, { 1872, 1680 }, { 0, 0 } };
static int mj_tall = MJ_LINES;          /* lines of a frame in this clip */
static int mj_is_y;                     /* room above and below */
static int mj_width = 1920, mj_height = MJ_LINES;
static int mj_moving = 0;               /* digital IS for this clip */

/* finished frames, for both tasks that need them */
static volatile int mj_buffer;          /* the last one, -1: none yet */
static volatile int mj_newest;          /* its frame number */
static volatile uint32_t mj_seen;

/* what the motion task found out. A shift belongs to a frame number, modulo MJ_SHIFTS. */
#define MJ_SHIFTS       16
/* us after the frame after the next one: a buffer is written again one frame later than that, the encoder needs 25 ms */
#define MJ_MOTION_WAIT  9000
static volatile int mj_motion_runs;
static volatile int mj_known;           /* shifts are known up to this frame */
static volatile int16_t mj_shifts[MJ_SHIFTS][2];
static volatile uint32_t mj_first_us;   /* when the first frame of the clip was finished */
static struct motion_lines *mj_lines;   /* two */

static void mj_callback(void *unused, uint32_t *result)
{
    mj_size = result[0];
    mj_error = result[1];
    mj_done_us = get_us_clock();
    mj_done = 1;
    give_semaphore(mj_sem);
}

static int mj_track(void);

/* one frame; 0: no answer or an error */
static int mj_encode(uint32_t yuv, int left, int top, uint32_t quality, int mode, uint32_t out, uint32_t out_size)
{
    void (*set_callback)(void *, uint32_t)  = (void *) 0xe010565b;
    void (*start)(uint32_t *, int)          = (void *) 0xe01055ff;
    void (*stop)(void)                      = (void *) 0xe0105601;
    void (*reset_callback)(void)            = (void *) 0xe0105665;
    void (*get_quant)(uint32_t *)           = (void *) 0xe02255e5;
    void (*get_huffman)(uint32_t *)         = (void *) 0xe02255d1;
    uint32_t args[12] = { yuv + top * MJ_PITCH * 2, MJ_PITCH, mj_width, mj_height, MJ_LEFT + left, 0, out, out_size, 0, quality, 0, 0 };
    get_quant(&args[8]);
    get_huffman(&args[10]);
    mj_done = mj_size = mj_error = 0;
    set_callback(mj_callback, 0);
    start(args, mode);
    for (int i = 0; i < 170 && !mj_done; i++)
    {
        take_semaphore(mj_sem, 3);
        mj_track();                     /* a frame can be finished meanwhile, its time has to be right */
    }
    int ok = mj_done && !mj_error;
    stop();
    reset_callback();
    return ok;
}

/* the list of the four buffers: address and state of each; 0 if it is not as expected */
static volatile uint32_t *mj_list(void)
{
    uint32_t control = MEM(MJ_BUFFERS + MJ_KIND * 4);
    if (!lv || control < 0x1000 || control >= 0x2000000) return 0;
    if (MEM(control) != MEM(MEM(MJ_MAGIC)) || MEM(control + 16) != MJ_COUNT) return 0;
    return (volatile uint32_t *) MEM(control + 8);
}

/* number of the last finished buffer */
static int mj_last(void)
{
    return MEM(MEM(MJ_BUFFERS + MJ_KIND * 4) + 28);
}

/* replace each buffer while nobody uses it */
static int mj_swap(const uint32_t *from, const uint32_t *to)
{
    int left = MJ_COUNT;
    for (int t = 0; t < 200 && left; t++)
    {
        uint32_t old = cli();
        volatile uint32_t *list = mj_list();
        for (int i = 0; list && i < MJ_COUNT; i++)
        {
            uint32_t state = list[i * 2 + 1];
            if (list[i * 2] == from[i] && (state == 0 || state >= 5)) { list[i * 2] = to[i]; left--; }
        }
        sei(old);
        if (!list) return 0;
        msleep(5);
    }
    return left == 0;
}

/* --- LiveView while recording ---
 * The step that makes the display's picture (e012c0a2, filter e01a113e) always reads 1080 lines: the upper half of a tall
 * frame, stretched. More lines would be too many for the buffers after it. So it reads every second line, 2160 in all:
 * most of 2280, or all of 1872 and some black ones. The distance of the lines is worked out in e01a1b2e and goes to a function in RAM that sets up all such reads;
 * the hook there changes it for this one caller only. */
#define MJ_OFFSETS      0x35506
#define MJ_OFFSETS_LR   0xe01a1b97      /* return address in e01a1b2e */
static int mj_lcd = 0;                  /* 0: not tried, 1: active, -1: failed */

static void __attribute__((used, noinline)) mj_change_offsets(int32_t *offsets, uint32_t caller)
{
    if (caller != MJ_OFFSETS_LR || path1_size[1] != (uint32_t) mj_tall) return;
    /* from the end of a row to the next one, for both halves of the picture; and back from the last row to the first */
    if (offsets[1] != MJ_PITCH * 2 - 2032 || offsets[3] != -(1079 * MJ_PITCH * 2 + 112)) return;
    if (offsets[0]) offsets[0] += MJ_PITCH * 2;
    offsets[1] += MJ_PITCH * 2;
    offsets[3] -= 1079 * MJ_PITCH * 2;
}

static void __attribute__((naked, used, noinline)) mj_offsets_hook(void)
{
    asm volatile(
        "push {r0-r3, ip, lr}\n"
        "mov r0, r1\n"
        "mov r1, lr\n"
        "ldr ip, =mj_change_offsets\n"
        "blx ip\n"
        "pop {r0-r3, ip, lr}\n"
        /* the instructions that were replaced */
        "push {r4-r7, lr}\n"
        "mov r5, r0\n"
        "ldr r6, =0x66264\n"
        "sub sp, sp, #36\n"
        "ldr r0, [r1, #40]\n"
        "ldr pc, =0x35511\n"
        ".ltorg\n");
}

static void mj_hook_lcd(void)
{
    static const uint16_t old_code[5] = { 0xb5f0, 0x4605, 0x4e55, 0xb089, 0x6a88 };
    uint32_t hook = (uint32_t) &mj_offsets_hook;
    /* ldr.w pc, [pc, #4]; the address has to be at a multiple of 4 */
    uint16_t new_code[5] = { 0xf8df, 0xf004, 0xbf00, hook, hook >> 16 };
    if (mj_lcd) return;
    mj_lcd = -1;
    if (!memcmp(old_code, (void *) MJ_OFFSETS, sizeof(old_code)) && MEM(0x35660) == 0x66264)
    {
        struct patch patch = {
            .addr = (uint8_t *) MJ_OFFSETS,
            .old_values = (uint8_t *) old_code,
            .new_values = (uint8_t *) new_code,
            .size = sizeof(new_code),
            .description = "crop200d: LiveView of tall frames",
            .is_instruction = 1,
        };
        int err = apply_patches(&patch, 1);
        if (!err && !memcmp(new_code, (void *) MJ_OFFSETS, sizeof(new_code))) mj_lcd = 1;
    }
}

static void mj_set_lines(int height)
{
    /* the display shows 2160 lines then, not 2370 */
    int shown = height == 1080 ? preview_height() : (2160 * 720 / (1920 * 3) + 4) & ~7;
    if (mj_lcd == 1 && picture_height)
    {
        /* black lines below the picture: move it down, so that it stays in the middle */
        picture_shift = height == 1080 ? 0 : MAX(shown - height * 720 / (1920 * 3), 0) / 2 & ~1;
        shrink_sizes[SHRINK_HEIGHT] = shown;
        picture_height = shown;
    }
    /* 1% more than DMA takes, as with 1080 */
    int used = lv_ratio[3];
    uint32_t ratio = ((height == 1080 ? 1090 : height * 101 / 100) * 250 + used - 1) / used;
    uint32_t old = cli();
    path1_size[1] = path1_size[5] = height;
    lv_ratio[6] = ratio;
    sei(old);
}

/* LiveView was stopped or lists Canon's buffers again: they are too small for more lines */
static void mj_guard(void)
{
    if (path1_size[1] <= 1080) return;
    volatile uint32_t *list = mj_list();
    int ours = list != 0;
    for (int i = 0; ours && i < MJ_COUNT; i++) ours = list[i * 2] == mj_new[i];
    if (!ours) mj_set_lines(1080);
}

/* for every frame of the sensor */
static void mj_vsync(void)
{
    mj_guard();
    if (mj_encoder_runs) mj_track();
}

static void mj_sleep(int ms)
{
    for (int t0 = get_ms_clock(); get_ms_clock() - t0 < ms; msleep(5)) mj_guard();
}

static void mj_end(const char *reason)
{
    if (!mj_stop) mj_reason = reason;
    mj_stop = 1;
}

static int mj_frame_us(void)
{
    return video_mode_fps == 25 ? 40000 : 41708;
}

/* keeps count of the finished frames; 0: LiveView is not as it should be */
static int mj_track(void)
{
    uint32_t old = cli();
    volatile uint32_t *list = mj_list();
    int ok = list && path1_size[1] == (uint32_t) mj_tall && MEM(DRIVE_STATE + 4) == 3;
    int last = ok ? mj_last() : -1;
    uint32_t now = get_us_clock();
    if (last >= 0 && last < MJ_COUNT && last != mj_buffer)
    {
        if (mj_buffer >= 0)
        {
            /* the buffers are used in turn; the clock tells if a whole round was missed */
            int step = (last - mj_buffer + MJ_COUNT) % MJ_COUNT;
            int frames = (now - mj_seen + mj_frame_us() / 2) / mj_frame_us();
            while (frames - step > MJ_COUNT / 2) step += MJ_COUNT;
            mj_newest += step;
        }
        mj_buffer = last;
        mj_seen = now;
    }
    sei(old);
    return ok;
}

/* address of a frame, one of the newest */
static uint32_t mj_address(int number)
{
    uint32_t old = cli();
    int i = (mj_buffer - (mj_newest - number) % MJ_COUNT + MJ_COUNT) % MJ_COUNT;
    sei(old);
    return mj_new[i];
}

/* measures every frame and works out the shift of the one before. At most half of the time: without the processor
 * Canon's LiveView tasks stop with an assert (v35). */
static void mj_motion_task(void *unused)
{
    struct stab_axis x = { 0 }, y = { 0 };
    int done = -1, turn = 0;
    while (!mj_stop)
    {
        mj_track();
        int number = mj_newest;
        if (mj_buffer < 0 || number == done) { msleep(2); continue; }
        uint32_t start = get_us_clock();
        motion_read(&mj_lines[turn], (const uint8_t *) mj_address(number) + MJ_LEFT * 2, MJ_PITCH * 2);
        if (done >= 0)
        {
            struct motion m = motion_compare(&mj_lines[!turn], &mj_lines[turn]);
            int sx = stab_step(&x, m.x, MJ_IS_X * 128), sy = stab_step(&y, m.y, mj_is_y * 128);
            /* whole pixels, and two at a time because they share their colour */
            sx = (sx + 128 * 101) / 256 * 2 - 100;
            sy = (sy + 128 * 200 + 64) / 128 - 200;
            for (int i = done; i < number; i++)
            {
                mj_shifts[i % MJ_SHIFTS][0] = COERCE(sx, -MJ_IS_X, MJ_IS_X);
                mj_shifts[i % MJ_SHIFTS][1] = COERCE(sy, -mj_is_y, mj_is_y);
            }
            mj_known = number - 1;
        }
        done = number;
        turn = !turn;
        msleep(2 + ((uint32_t) get_us_clock() - start) / 1000);
    }
    mj_motion_runs = 0;
}

/* high priority: a frame has to be encoded before Canon writes to its buffer again */
static void mj_encoder_task(void *unused)
{
    int part = 0, errors = 0;
    uint32_t used = mj_parts[0].from;
    int next = 0;                       /* frame number */
    int left = mj_moving ? MJ_IS_X : 0, top = mj_moving ? mj_is_y : 0;

    while (!mj_stop)
    {
        if (!mj_track()) { mj_end("LiveView stopped"); break; }
        uint32_t now = get_us_clock();
        int newest = mj_newest;
        uint32_t seen = mj_seen;
        if (mj_buffer < 0 || next > newest) { msleep(2); continue; }

        /* the one before the newest is safe for at least one more frame, older ones are not */
        int oldest = newest - (mj_moving && (uint32_t) (now - mj_seen) < MJ_MOTION_WAIT + 3000 ? 2 : 1);
        if (next < oldest)
        {
            mj_skipped += oldest - next;
            next = oldest;
        }
        if (mj_moving)
        {
            /* the motion of the next frame is needed first; if that takes too long, stay where the last one was */
            int wait = newest - next < 2 || (uint32_t) (now - mj_seen) < MJ_MOTION_WAIT;
            if (mj_known < next && wait) { msleep(2); continue; }
            if (mj_known >= next)
            {
                left = MJ_IS_X + mj_shifts[next % MJ_SHIFTS][0];
                top  = mj_is_y + mj_shifts[next % MJ_SHIFTS][1];
            }
        }
        if (used + MJ_OUT_MAX > mj_parts[part].to)
        {
            int other = (part + 1) % mj_part_count;
            if (mj_parts[other].waiting) { mj_end("Card too slow"); break; }
            part = other;
            used = mj_parts[part].from;
        }
        int n = mj_count;
        if (n >= MJ_CLIP_MAX) { mj_end("Longest clip"); break; }
        if (n - mj_written >= MJ_QUEUE - 1) { mj_end("Card too slow"); break; }

        int ok = mj_encode(mj_address(next), left, top, mj_qualities[mj_quality], MJ_SIGNED, used, MJ_OUT_MAX);
        if (ok && mj_size > 0 && mj_size <= MJ_OUT_MAX)
        {
            errors = 0;
            if (!n) mj_first_us = seen - (newest - next) * mj_frame_us();
            mj_frames[n].number = next;
            mj_frames[n].size = mj_size;
            mj_queue[n % MJ_QUEUE] = used;
            mj_queue_part[n % MJ_QUEUE] = part;
            uint32_t old = cli();
            mj_parts[part].waiting++;
            mj_count = n + 1;
            sei(old);
            used += (mj_size + 0xfff) & ~0xfff;
        }
        else
        {
            mj_skipped++;
            if (++errors >= 5) { mj_end("Encoder error"); break; }
        }
        next++;
    }
    mj_encoder_runs = 0;
}

/* --- MOV file: 4096 bytes with the start of "mdat", the JPEGs, each at a multiple of 4096, then the tables --- */
static uint8_t *mj_p;
static void mj_32(uint32_t v) { mj_p[0] = v >> 24; mj_p[1] = v >> 16; mj_p[2] = v >> 8; mj_p[3] = v; mj_p += 4; }
static void mj_16(uint32_t v) { mj_p[0] = v >> 8; mj_p[1] = v; mj_p += 2; }
static void mj_zero(int words) { while (words-- > 0) mj_32(0); }
static uint8_t * mj_open_atom(const char *name)
{
    uint8_t *start = mj_p;
    mj_p += 4;
    for (int i = 0; i < 4; i++) *mj_p++ = name[i];
    return start;
}
static void mj_close_atom(uint8_t *start)
{
    uint8_t *end = mj_p;
    mj_p = start;
    mj_32(end - start);
    mj_p = end;
}
static void mj_matrix(void)
{
    mj_32(0x10000); mj_zero(3); mj_32(0x10000); mj_zero(3); mj_32(0x40000000);
}

static int mj_write_head(FILE *f, uint8_t *block, uint32_t data)
{
    memset(block, 0, 4096);
    mj_p = block;
    uint8_t *a = mj_open_atom("ftyp");
    memcpy(mj_p, "qt  ", 4); mj_p += 4; mj_32(0x200); memcpy(mj_p, "qt  ", 4); mj_p += 4;
    mj_close_atom(a);
    a = mj_open_atom("free");
    mj_p = block + 4096 - 16;
    mj_close_atom(a);
    mj_32(1); memcpy(mj_p, "mdat", 4); mj_p += 4;       /* 1: the size has 64 bits */
    mj_32(0); mj_32(data + 16);
    return FIO_WriteFile(f, block, 4096) == 4096;
}

static int mj_scale(void) { return video_mode_fps == 25 ? 25000 : 24000; }
static int mj_step(void)  { return video_mode_fps == 25 ? 1000 : 1001; }

/* sound of a clip with these frames, in bytes */
static uint32_t mj_sound_bytes(int count)
{
    uint32_t frames = mj_frames[count - 1].number - mj_frames[0].number + 1;
    return frames * mj_step() / (mj_scale() / 1000) * (SND_RATE / 1000) * SND_BYTES;
}

/* a track up to the start of its table of samples */
static uint8_t *mj_open_track(int number, int scale, uint32_t length, uint32_t movie_length, uint8_t **open)
{
    int sound = number == 2;
    open[0] = mj_open_atom("trak");
    uint8_t *a = mj_open_atom("tkhd");
    mj_32(0xf); mj_zero(2); mj_32(number); mj_32(0); mj_32(movie_length); mj_zero(3); mj_32(sound ? 0x1000000 : 0);
    mj_matrix(); mj_32(sound ? 0 : mj_width * 3 << 16); mj_32(sound ? 0 : mj_height << 16);
    mj_close_atom(a);
    open[1] = mj_open_atom("mdia");
    a = mj_open_atom("mdhd");
    mj_zero(3); mj_32(scale); mj_32(length); mj_32(0);
    mj_close_atom(a);
    a = mj_open_atom("hdlr");
    mj_32(0); memcpy(mj_p, sound ? "mhlrsoun" : "mhlrvide", 8); mj_p += 8; mj_zero(4);
    mj_close_atom(a);
    open[2] = mj_open_atom("minf");
    a = mj_open_atom(sound ? "smhd" : "vmhd");
    if (sound) mj_zero(2);
    else { mj_32(1); mj_zero(2); }
    mj_close_atom(a);
    a = mj_open_atom("hdlr");
    mj_32(0); memcpy(mj_p, "dhlrurl ", 8); mj_p += 8; mj_zero(4);
    mj_close_atom(a);
    uint8_t *dinf = mj_open_atom("dinf");
    a = mj_open_atom("dref");
    mj_32(0); mj_32(1); mj_32(12); memcpy(mj_p, "url ", 4); mj_p += 4; mj_32(1);
    mj_close_atom(a);
    mj_close_atom(dinf);
    return open[3] = mj_open_atom("stbl");
}

static void mj_close_track(uint8_t **open)
{
    for (int i = 3; i >= 0; i--) mj_close_atom(open[i]);
}

static void mj_sound_track(uint32_t movie_length)
{
    uint8_t *open[4], *a;
    int samples = snd_taken / SND_BYTES;
    int last = (snd_taken - (snd_chunks - 1) * SND_CHUNK) / SND_BYTES;      /* in the last chunk, the others are full */
    mj_open_track(2, SND_RATE, samples, movie_length, open);
    a = mj_open_atom("stsd");
    mj_32(0); mj_32(1);
    uint8_t *sowt = mj_open_atom("sowt");               /* 16 bit, low byte first */
    mj_32(0); mj_32(1);
    mj_zero(2); mj_16(2); mj_16(16); mj_32(0); mj_32((uint32_t) SND_RATE << 16);
    mj_close_atom(sowt);
    mj_close_atom(a);
    a = mj_open_atom("stts");
    mj_32(0); mj_32(1); mj_32(samples); mj_32(1);
    mj_close_atom(a);
    a = mj_open_atom("stsc");
    mj_32(0); mj_32(snd_chunks > 1 ? 2 : 1);
    if (snd_chunks > 1) { mj_32(1); mj_32(SND_CHUNK / SND_BYTES); mj_32(1); }
    mj_32(snd_chunks); mj_32(last); mj_32(1);
    mj_close_atom(a);
    a = mj_open_atom("stsz");
    mj_32(0); mj_32(SND_BYTES); mj_32(samples);
    mj_close_atom(a);
    a = mj_open_atom("stco");
    mj_32(0); mj_32(snd_chunks);
    for (int i = 0; i < snd_chunks; i++) mj_32(snd_offsets[i]);
    mj_close_atom(a);
    mj_close_track(open);
}

static int mj_tables(uint8_t *block, int count)
{
    int scale = mj_scale(), step = mj_step();
    uint32_t length = (mj_frames[count - 1].number - mj_frames[0].number + 1) * step;
    mj_p = block;
    uint8_t *moov = mj_open_atom("moov"), *a;
    a = mj_open_atom("mvhd");
    mj_zero(3); mj_32(scale); mj_32(length); mj_32(0x10000); mj_16(0x100); mj_16(0); mj_zero(2);
    mj_matrix(); mj_zero(6); mj_32(3);
    mj_close_atom(a);
    uint8_t *open[4];
    mj_open_track(1, scale, length, length, open);
    a = mj_open_atom("stsd");
    mj_32(0); mj_32(1);
    uint8_t *jpeg = mj_open_atom("jpeg");
    mj_32(0); mj_32(1);                                 /* data reference 1 */
    mj_zero(3); mj_32(0x3ff);
    mj_16(mj_width); mj_16(mj_height); mj_32(0x480000); mj_32(0x480000); mj_32(0); mj_16(1);
    mj_zero(8);
    mj_16(24); mj_16(0xffff);
    uint8_t *pasp = mj_open_atom("pasp");               /* a pixel is three times as wide as high */
    mj_32(3); mj_32(1);
    mj_close_atom(pasp);
    mj_close_atom(jpeg);
    mj_close_atom(a);

    /* a skipped frame makes the one before it longer */
    a = mj_open_atom("stts");
    mj_32(0);
    uint8_t *runs_at = mj_p;
    mj_p += 4;
    int runs = 0, run = 0, last = 0;
    for (int i = 0; i < count; i++)
    {
        int frames = i + 1 < count ? (int) (mj_frames[i + 1].number - mj_frames[i].number) : 1;
        if (run && frames != last) { mj_32(run); mj_32(last * step); runs++; run = 0; }
        last = frames;
        run++;
    }
    mj_32(run); mj_32(last * step); runs++;
    uint8_t *here = mj_p;
    mj_p = runs_at; mj_32(runs); mj_p = here;
    mj_close_atom(a);
    a = mj_open_atom("stsc");
    mj_32(0); mj_32(1); mj_32(1); mj_32(1); mj_32(1);
    mj_close_atom(a);
    a = mj_open_atom("stsz");
    mj_32(0); mj_32(0); mj_32(count);
    for (int i = 0; i < count; i++) mj_32(mj_frames[i].size);
    mj_close_atom(a);
    a = mj_open_atom("stco");
    mj_32(0); mj_32(count);
    for (int i = 0; i < count; i++) mj_32(mj_frames[i].offset);
    mj_close_atom(a);
    mj_close_track(open);
    if (snd_taken) mj_sound_track(length);
    mj_close_atom(moov);
    return mj_p - block;
}
#define MJ_TABLES_MAX   (8192 + MJ_CLIP_MAX * 16 + SND_CHUNKS * 4)

/* frames that are next to each other in memory go to the card in one piece, large ones are faster.
 * Returns the bytes, -1: error */
static int mj_write_some(FILE *f, uint32_t position, int all)
{
    int from = mj_written, to = from, count = mj_count;
    if (from == count) return 0;
    uint32_t start = mj_queue[from % MJ_QUEUE], end = start;
    int part = mj_queue_part[from % MJ_QUEUE];
    while (to < count && mj_queue[to % MJ_QUEUE] == end && mj_queue_part[to % MJ_QUEUE] == part && end - start < MJ_WRITE_MAX)
    {
        mj_frames[to].offset = position + (end - start);
        end += (mj_frames[to].size + 0xfff) & ~0xfff;
        to++;
    }
    if (!all && to == count && end - start < 3 * 1024 * 1024) return 0;
    if (FIO_WriteFile(f, (void *) start, end - start) != (int) (end - start)) return -1;
    uint32_t old = cli();
    mj_parts[part].waiting -= to - from;
    mj_written = to;
    sei(old);
    return end - start;
}

/* four buffers for the picture, the rest for the JPEGs */
static int mj_split_memory(struct memSuite *suite)
{
    int found = 0;
    mj_part_count = 0;
    for (struct memChunk *c = suite ? GetFirstChunkFromSuite(suite) : 0; c; c = GetNextMemoryChunk(suite, c))
    {
        uint32_t from = (uint32_t) UNCACHEABLE(GetMemoryAddressOfMemoryChunk(c));
        uint32_t to = from + GetSizeOfMemoryChunk(c);
        from = (from + 0xfff) & ~0xfff;
        while (found < MJ_COUNT && from + MJ_FRAME_MAX + 0x10000 <= to)
        {
            mj_new[found++] = from;
            from = (from + MJ_FRAME_MAX + 0x10fff) & ~0xfff;
        }
        while (mj_part_count < COUNT(mj_parts) && to >= from + MJ_OUT_MAX)
        {
            uint32_t end = to - from < MJ_PART_MAX + MJ_OUT_MAX ? to : from + MJ_PART_MAX;
            mj_parts[mj_part_count].from = from;
            mj_parts[mj_part_count].to = end;
            mj_parts[mj_part_count++].waiting = 0;
            from = end;
        }
    }
    return found == MJ_COUNT && mj_part_count >= 2;
}

/* The time, like RAW video: at the right end of the upper info bar. Orange: frames were skipped or the card is almost too
 * slow, yellow: starting or finishing. */
static LVINFO_UPDATE_FUNC(mj_status)
{
    LVINFO_BUFFER(16);
    if (mj_state == MJ_IDLE) return;
    int s = mj_state == MJ_STARTING ? 0 : mj_count * mj_step() / mj_scale();
    int busy = 0;
    for (int i = 0; i < mj_part_count; i++) busy += mj_parts[i].waiting != 0;
    snprintf(buffer, sizeof(buffer), "%02d:%02d", s / 60, s % 60);
    item->color_bg = mj_state != MJ_RECORDING ? COLOR_YELLOW
        : mj_skipped || busy >= mj_part_count - 1 ? COLOR_ORANGE : COLOR_GREEN1;
    if (mj_state != MJ_RECORDING) item->color_fg = COLOR_BLACK;
}
static struct lvinfo_item mj_info = {
    .name = "MJPEG status",
    .which_bar = LV_TOP_BAR_ONLY,
    .update = mj_status,
    .preferred_position = 50,
    .priority = 10,
};

static void mj_show(void)
{
    if (gui_menu_shown()) return;
    if (get_global_draw()) { lens_display_set_dirty(); return; }
    int s = mj_count * mj_step() / mj_scale();
    bmp_printf(FONT(FONT_MED, COLOR_WHITE, COLOR_BG_DARK), 600, 45, "%02d:%02d", s / 60, s % 60);
}

static void mj_record_task(void *unused)
{
    char name[64];
    struct memSuite *suite = 0;
    FILE *f = 0;
    uint8_t *tables = 0;
    uint32_t position = 4096;
    int ok = 0, swapped = 0, opened = 0;
    void (*prepare)(uint32_t *) = (void *) 0xe01052b9;
    void (*open)(void)          = (void *) 0xe0105311;
    void (*close)(void)         = (void *) 0xe0105605;

    powersave_prohibit();
    set_recording_custom(CUSTOM_RECORDING_MJPEG);
    mj_count = mj_written = mj_skipped = 0;
    mj_reason = "Could not start";
    mj_moving = mj_is;
    mj_width = mj_moving ? MJ_IS_WIDTH : 1920;
    mj_tall = mo_lines = mj_sizes[whole_applied].lines;
    mj_height = mj_moving ? mj_sizes[whole_applied].is_lines : mj_tall;
    mj_is_y = (mj_tall - mj_height) / 2;
    snd_taken = 0;
    mj_buffer = -1;
    mj_newest = 0;
    mj_known = -1;
    name[0] = 0;

    int free_mb = get_free_space_32k(get_shooting_card()) / 32;
    uint32_t file_max = free_mb > 4000 ? MJ_FILE_MAX : (uint32_t) MAX(free_mb - 64, 0) << 20;
    if (!mj_sem) mj_sem = create_named_semaphore("mjpeg", 0);
    while (mj_sem && take_semaphore(mj_sem, 1) == 0);
    mj_frames = fio_malloc(MJ_CLIP_MAX * sizeof(struct mj_frame));
    tables = fio_malloc(MJ_TABLES_MAX);
    if (mj_moving) mj_lines = malloc(2 * sizeof(struct motion_lines));
    int memory = mj_frames && tables && (!mj_moving || mj_lines);
    volatile uint32_t *list = mj_list();
    if (file_max < (64u << 20)) mj_reason = "Card full";
    else if (mj_sem && memory && list && path1_size[1] == 1080 && lv_sizes[0][6] == (uint32_t) path1_size)
    {
        suite = shoot_malloc_suite(0);
        ok = mj_split_memory(suite);
    }
    if (ok)
    {
        struct tm now;
        uint32_t size;
        LoadCalendarFromRTC(&now);
        /* no %c here: the camera's snprintf repeats the letter */
        const char *folder = get_dcim_dir();
        char letter = 'J';
        snprintf(name, sizeof(name), "%s/J%02d-%02d%02d.MOV", folder, now.tm_mday, now.tm_hour, now.tm_min);
        while (FIO_GetFileSize(name, &size) == 0 && ++letter <= 'Z') name[strlen(folder) + 1] = letter;
        f = letter <= 'Z' ? FIO_CreateFile(name) : 0;
        ok = f && mj_write_head(f, tables, 0);
    }
    if (ok)
    {
        /* e00e57ee: no lock, read channel, write channel, power registers, their number, strips of 20*32 pixels */
        uint32_t setup[8] = { 0, 0, 0x2a, 0xf, 0xe0aa8a04, 6, 0x14, 0 };
        prepare(setup);
        open();
        opened = 1;
        for (int i = 0; i < MJ_COUNT; i++) mj_old[i] = list[i * 2];
        swapped = 1;
        /* LiveView shows some lines below a smaller picture. 0 is black here */
        for (int i = 0; i < MJ_COUNT && mj_tall < 2160; i++)
            memset((void *) (mj_new[i] + mj_tall * MJ_PITCH * 2), 0, (2160 - mj_tall) * MJ_PITCH * 2);
        ok = mj_swap(mj_old, mj_new);
    }
    if (ok && mj_sound) snd_start();
    if (ok)
    {
        mj_hook_lcd();
        mj_set_lines(mj_tall);
        mj_sleep(300);                  /* every buffer has a tall frame now */
        ok = path1_size[1] == (uint32_t) mj_tall;
    }

    if (ok)
    {
        if (!mj_stop) mj_reason = "OK";
        mj_encoder_runs = 1;
        mj_state = MJ_RECORDING;
        task_create("mjpeg_enc", 0x0f, 0x1000, mj_encoder_task, 0);
        if (mj_moving)
        {
            mj_motion_runs = 1;
            task_create("mjpeg_is", 0x16, 0x1000, mj_motion_task, 0);
        }
        int shown = 0, begun = 0;
        while (mj_encoder_runs || mj_written < mj_count)
        {
            if (mj_stop && mj_state == MJ_RECORDING) mj_state = MJ_STOPPING;
            int bytes = mj_write_some(f, position, !mj_encoder_runs);
            if (bytes < 0) { mj_end("Write error"); break; }
            position += bytes;
            if (!begun && mj_count)
            {
                /* the picture was taken about one frame before it was finished */
                snd_begin(mj_first_us - mj_frame_us());
                begun = 1;
            }
            /* also while the last frames are written: the ring holds only 4 seconds */
            int sound = begun ? snd_write_some(f, position, mj_encoder_runs ? 0 : mj_sound_bytes(mj_count), 0) : 0;
            if (sound < 0) { mj_end("Write error"); break; }
            position += sound;
            if (position > file_max) mj_end(file_max == MJ_FILE_MAX ? "4 GB" : "Card full");
            if (get_ms_clock() - shown > 500) { shown = get_ms_clock(); mj_show(); }
            if (!bytes) msleep(20);
            /* once the last frame is encoded, LiveView can have its own buffers back while the rest is written */
            if (!mj_encoder_runs && !mj_motion_runs && path1_size[1] != 1080) mj_set_lines(1080);
        }
        for (int i = 0; i < 200 && (mj_encoder_runs || mj_motion_runs); i++) msleep(10);
    }
    mj_state = MJ_STOPPING;
    if (f && mj_written)
    {
        /* the sound up to the last frame */
        uint32_t end = mj_sound_bytes(mj_written);
        for (int i = 0; i < 10 && snd_on && snd_total < snd_from + end + SND_MARGIN; i++) { msleep(10); snd_look(); }
        for (int bytes; (bytes = snd_write_some(f, position, end, 1)) > 0; ) position += bytes;
    }
    snd_stop();
    if (opened) close();

    /* first the lines, then the buffers */
    mj_set_lines(1080);
    if (swapped)
    {
        msleep(300);
        mj_swap(mj_new, mj_old);
        msleep(lv ? 200 : 700);
    }

    int count = mj_written;
    int saved = 0;
    if (f)
    {
        if (count)
        {
            int size = mj_tables(tables, count);
            saved = FIO_WriteFile(f, tables, size) == size;
            FIO_SeekSkipFile(f, 0, SEEK_SET);
            saved &= mj_write_head(f, tables, position - 4096);
        }
        FIO_CloseFile(f);
        if (!count) FIO_RemoveFile(name);
    }


    /* Canon still writes to our memory if some buffer could not go back: keep it then */
    volatile uint32_t *current = mj_list();
    int in_use = 0;
    for (int i = 0; swapped && current && i < MJ_COUNT; i++) in_use |= current[i * 2] == mj_new[i];
    if (suite && !in_use) shoot_free_suite(suite);
    if (tables) fio_free(tables);
    if (mj_frames) fio_free(mj_frames);
    mj_frames = 0;
    if (mj_lines) free(mj_lines);
    mj_lines = 0;

    if (saved) NotifyBox(4000, "%s: %d frames, %d skipped%s", streq(mj_reason, "OK") ? "Saved" : mj_reason, count, mj_skipped,
        mj_sound && !snd_taken ? ", NO SOUND" : "");
    else NotifyBox(5000, "MJPEG: %s", streq(mj_reason, "OK") ? "file not saved" : mj_reason);
    set_recording_custom(CUSTOM_RECORDING_NOT_RECORDING);
    redraw();
    powersave_permit();
    mj_state = MJ_IDLE;
}

/* 0: Canon does not get the key */
static unsigned int mj_keypress(unsigned int key)
{
    if (mj_state != MJ_IDLE)
    {
        switch (key)
        {
            case MODULE_KEY_REC:
            case MODULE_KEY_LV:
                mj_end("OK");
                return 0;
            case MODULE_KEY_PRESS_ZOOMIN:
            case MODULE_KEY_MENU:
            case MODULE_KEY_PLAY:
            case MODULE_KEY_Q:
            case MODULE_KEY_TRASH:
                return 0;
        }
        return 1;
    }
    if (!mj_on || mj_raw_on || (key != MODULE_KEY_REC && key != MODULE_KEY_LV)) return 1;
    if (!liveview_display_idle() || RECORDING || CANON_RECORDING) return 1;
    if (!mj_ready)
    {
        if (!mj_sizes[applied].lines) return 1;     /* Canon's movie */
        NotifyBox(2000, "MJPEG: not ready");
        return 0;
    }
    mj_stop = 0;
    mj_state = MJ_STARTING;
    task_create("mjpeg_rec", 0x19, 0x2000, mj_record_task, 0);
    return 0;
}
