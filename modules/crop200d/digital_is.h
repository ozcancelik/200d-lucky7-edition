/* --- Digital IS ---
 * Canon's code that moves every LiveView frame by a given amount is complete, but the three functions that work out
 * the amount are empty in the 200D and stop the camera with an assert (LvImgStabilizeController.c, e00823cc, e00823d6,
 * e00823e0). They are replaced here, then LiveView is started in Canon's own mode for digital IS ("EIS1").
 * How far to move a frame comes from Canon's own motion vectors, see VECTORS and stabilize.h. For MP4 clips only;
 * MJPEG video has its own way, see mjpeg.h.
 * Only RAM is changed, and not Canon's property 0x80000055, so a restart brings everything back. See doc/200D.md. */
#define IS_FUNCS        0xe00823cc      /* three functions of 10 bytes, then the start of the next one */
#define LV_CONTROL      0x6e2834        /* LiveView controller */
#define LV_CONTROL_PTR  0x4834
#define LV_STATE_MOVIE  (LV_CONTROL + 0x5d0 + 2 * 0x44)     /* what LiveView does in movie mode; and state 3 */
#define LV_STATE_3      (LV_CONTROL + 0x5d0 + 3 * 0x44)
#define STATE_MODE      0x10            /* 6: 1080p, 15: 1080p with digital IS 1 */
#define STATE_IS        0x30            /* 0: none, 1: digital IS 1 */
#define MODE_1080P      6
#define MODE_720P       5
#define MODE_1080P_IS   15
#define IS_PIXEL        717             /* H13 and H23 for one pixel of the 1920x1080 clip, measured */

static CONFIG_INT("crop200d.is", is_choice, 0);          /* menu */
static int is_applied = 0;              /* LiveView is set up for digital IS */
static int is_patch = 0;                /* 0: not tried, 1: active, -1: failed */
static int is_refused = 0;
static int is_lost = 0;                 /* Canon went back to its normal mode by itself */
static volatile uint32_t is_frames;     /* moved by us so far */

/* Motion vectors: "Vecky", Canon's hardware for its panning assist, compares every LiveView frame with the one before.
 * Its registers are only read here. */
#define VECTORS         0xd0051800      /* 128 x 2 words: x and y, 14 bits each, and a quality of 4 bits; 30 are used */
#define VECTORS_DONE    (0x10050 + 0x18)    /* called with (+0x1c) when a frame is finished; panning assist uses it */

/* A result is there long before the shift of the same frame is needed: Canon asks for that two calls later. So the
 * motion of one more frame is known already. */
static struct stab_state stab_state;
/* motion the matrix function has not seen */
static volatile int stab_sum_x = 0, stab_sum_y = 0;
static struct stab_axis stab_x, stab_y;

static void vectors_done(void *unused)
{
    uint32_t words[STAB_BLOCKS * 2];
    for (int i = 0; i < STAB_BLOCKS * 2; i++) words[i] = MEM(VECTORS + i * 4);
    struct stab_motion m = stab_measure(words, &stab_state);
    uint32_t old = cli();
    stab_sum_x += m.x;
    stab_sum_y += m.y;
    sei(old);
}

/* Canon calls these for every frame, from its own task. The first argument is not used. */
static void is_matrix(uint32_t frame, volatile int32_t *p)
{
    is_frames++;
    uint32_t old = cli();
    int x = stab_sum_x, y = stab_sum_y;
    stab_sum_x = stab_sum_y = 0;
    sei(old);
    /* 1/128 pixel */
    int h = stab_step(&stab_x, x, STAB_LIMIT_X) * IS_PIXEL / 128;
    int v = stab_step(&stab_y, y, STAB_LIMIT_Y) * IS_PIXEL / 128;
    p[1] = 0x8000;                      /* H11, 1.0 */
    p[2] = 0;
    p[3] = h;                           /* H13, positive: the picture goes to the left */
    p[4] = 0;
    p[5] = 0x8000;                      /* H22 */
    p[6] = v;                           /* H23, up */
    p[7] = 0;                           /* H31, H32 */
    p[0] = 0;                           /* 1: Canon's "do nothing" */
}

static void is_rolling_shutter(uint32_t frame, volatile int32_t *p)
{
    for (int i = 1; i < 20; i++) p[i] = 0;
    p[0] = 1;                           /* do nothing */
}

/* parameters for a later stage; its two blocks also start with a "do nothing" word. Nobody else fills them. */
static void is_compensation(uint32_t frame, volatile uint32_t *p)
{
    volatile uint32_t *a = (volatile uint32_t *) p[2];
    volatile uint32_t *b = (volatile uint32_t *) p[3];
    p[0] = 0x400;
    p[1] = 0;
    p[4] = 0;
    p[5] = 0;
    a[0] = 1;
    b[0] = 1;
}

static void replace_is_functions(void)
{
    static const uint16_t old_code[16] = {
        0x22c0, 0xa110, 0xa018, 0xf16f, 0xb45f,
        0x22cf, 0xa10d, 0xa016, 0xf16f, 0xb45a,
        0x22e0, 0xa10b, 0xa013, 0xf16f, 0xb455,
        0xb508 };
    uint16_t new_code[16];
    uint32_t f[3] = { (uint32_t) &is_matrix, (uint32_t) &is_rolling_shutter, (uint32_t) &is_compensation };
    is_patch = -1;
    if (memcmp(old_code, (void *) IS_FUNCS, sizeof(old_code)))
    {
        return;
    }
    memcpy(new_code, old_code, sizeof(new_code));
    /* ldr.w pc, [pc, #n] and the address; the second function is not at a multiple of 4 */
    new_code[0]  = 0xf8df; new_code[1]  = 0xf000; new_code[2]  = f[0]; new_code[3]  = f[0] >> 16;
    new_code[5]  = 0xf8df; new_code[6]  = 0xf004; new_code[8]  = f[1]; new_code[9]  = f[1] >> 16;
    new_code[10] = 0xf8df; new_code[11] = 0xf000; new_code[12] = f[2]; new_code[13] = f[2] >> 16;
    struct patch patch = {
        .addr = (uint8_t *) IS_FUNCS,
        .old_values = (uint8_t *) old_code,
        .new_values = (uint8_t *) new_code,
        .size = sizeof(new_code),
        .description = "crop200d: digital IS functions",
        .is_instruction = 1,
    };
    int err = apply_patches(&patch, 1);
    if (!err && !memcmp(new_code, (void *) IS_FUNCS, sizeof(new_code))) is_patch = 1;
}

static void switch_mode(uint32_t addr, int on)
{
    uint32_t mode = MEM(addr);
    if (on) { if (mode == MODE_1080P) MEM(addr) = MODE_1080P_IS; }
    else if (mode == 15 || mode == 16) MEM(addr) = MODE_1080P;
    else if (mode == 17 || mode == 18) MEM(addr) = MODE_720P;
}

/* only while LiveView is off */
static void switch_is(int on)
{
    if (on && is_patch == 0) replace_is_functions();
    int ok = MEM(LV_CONTROL_PTR) == LV_CONTROL;
    /* without our functions this mode is an assert */
    if (on) ok = ok && is_patch == 1 && MEM(LV_STATE_MOVIE + STATE_IS) == 0
              && MEM(LV_STATE_MOVIE + STATE_MODE) == MODE_1080P;
    if (!ok)
    {
        if (on) is_refused = 1;
        return;
    }
    uint32_t old = cli();
    MEM(LV_STATE_MOVIE + STATE_IS) = on;
    MEM(LV_STATE_3 + STATE_IS) = on;
    /* Canon works the mode out again from the IS word when the movie settings change, so it can be a 720p one by now.
     * A digital IS mode without the IS word would be an assert: never leave one behind. */
    switch_mode(LV_STATE_MOVIE + STATE_MODE, on);
    switch_mode(LV_STATE_3 + STATE_MODE, on);
    sei(old);
    is_applied = on;
    is_frames = 0;
    memset(&stab_state, 0, sizeof(stab_state));
    memset(&stab_x, 0, sizeof(stab_x));
    memset(&stab_y, 0, sizeof(stab_y));
    stab_sum_x = stab_sum_y = 0;
}

/* Canon calls us when the vectors of a frame are ready */
static void use_vectors(int on)
{
    static int told = 0;
    uint32_t now = MEM(VECTORS_DONE), ours = (uint32_t) &vectors_done;
    if (!on)
    {
        if (now == ours) MEM(VECTORS_DONE) = 0;
        told = 0;
        return;
    }
    if (!now)
    {
        MEM(VECTORS_DONE + 4) = 0;
        MEM(VECTORS_DONE) = ours;
    }
    if (told) return;
    told = 1;
    NotifyBox(4000, now && now != ours ? "Digital IS not possible, restart the camera" : "Digital IS on");
}
