/* Canon's hardware decoders, 200D 1.0.1. See doc/200D.md.
 *
 * LiveView holds some of the resources they need: waiting for those would never end. So LiveView has to be off, and
 * dec_free looks before anything is locked. All addresses have to be uncacheable ones, Canon's code asserts that. */
#define DEC_CHECK       ((int (*)(struct LockEntry *)) 0xe04b38b3)      /* 0: all of them are free */

static uint32_t dec_raw_ids[]  = { 0x320022, 0x320003, 0x0e0000, 0x0f0000, 0x260014, 0x26003c, 0x260074 };
static struct LockEntry *dec_raw_lock, *dec_jpeg_lock;
static struct semaphore *dec_sem;
static volatile uint32_t dec_status;

static int dec_init(void)
{
    if (!is_camera("200D", "1.0.1")) return 0;
    if (!dec_raw_lock)  dec_raw_lock  = CreateResLockEntry(dec_raw_ids, COUNT(dec_raw_ids));
    if (!dec_jpeg_lock) dec_jpeg_lock = CreateResLockEntry((uint32_t *) 0xe0805414, 33);    /* Canon's own list */
    if (!dec_sem) dec_sem = create_named_semaphore("mlv_play_decode", SEM_CREATE_LOCKED);
    return dec_raw_lock && dec_jpeg_lock && dec_sem;
}

static int dec_free(int jpeg)
{
    return !lv && !DEC_CHECK(jpeg ? dec_jpeg_lock : dec_raw_lock);
}

static void dec_more(int unused) { }                    /* the decoder wants more data than there is */
static void dec_done(void *unused) { give_semaphore(dec_sem); }

/* lossless RAW to packed RAW, 0: failed */
static int dec_raw(void *in, int size, void *out, int width, int height, int bpp)
{
    /* e0131430. type: 0 = 10 bit, 2 = 12 bit, 4 = 14 bit; the picture is xa * xn + xb by ya * yn + yb */
    static struct { uint32_t out, type, packed, pitch, x, y, xa, xb, xn, ya, yb, yn; } args;
    static struct { uint32_t address, size; } mem;
    static struct { uint32_t read, write, *ids, count; } chan = { 48, 17, 0, 0 };   /* count 0: we do the locking */

    if (!dec_free(0) || (LockEngineResources(dec_raw_lock) & 1)) return 0;
    while (take_semaphore(dec_sem, 1) == 0);
    memset(&args, 0, sizeof(args));
    args.out = (uint32_t) UNCACHEABLE(out);
    args.type = bpp - 10;
    args.packed = 1;
    args.pitch = args.xb = width;
    args.yb = height;
    mem.address = (uint32_t) UNCACHEABLE(in);
    mem.size = size;

    ((void (*)(void *)) 0xe013118d)(&chan);
    ((void (*)(void *, void *, void *, void *, volatile uint32_t *)) 0xe0131431)(&args, dec_more, dec_done, 0, &dec_status);
    ((void (*)(void *, int)) 0xe0131657)(&mem, 1);
    int late = take_semaphore(dec_sem, 500);
    if (late) ((void (*)(void)) 0xe0131707)();          /* abort */
    ((void (*)(void)) 0xe01316d9)();
    UnLockEngineResources(dec_raw_lock);
    return !late && !dec_status;
}

/* JPEG to YUV 4:2:2, with the function of Canon's own test. It locks what it needs. */
static int dec_jpeg(void *in, int size, void *out, int width, int height)
{
    int w = width, h = height;
    if (!dec_free(1)) return 0;
    struct memSuite *suite = CreateMemorySuite(UNCACHEABLE(in), size, 0);
    if (!suite) return 0;
    ((int (*)(struct memSuite *, void *, int *, int *)) 0xe0091fc7)(suite, UNCACHEABLE(out), &w, &h);
    DeleteMemorySuite(suite);
    return w == width && h == height;
}
