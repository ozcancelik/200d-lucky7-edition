/* Lossless raw compression on DIGIC 7. Only 200D 1.0.1 so far. Included by lossless.c.
 *
 * Canon's still-photo path (Mem1ToRaw) reads raw through read channel 48 and the JPEG
 * core, then writes through channel 17. A small YUV thumbnail always comes out on channel 3.
 *
 * We call the lowest layer directly instead of Canon's wrapper (e00c1112), because:
 *  - the wrapper has a fixed 6288x4056 geometry
 *  - the wrapper reprograms four shared memory ports (0xD0003200/04/38/3C) that LiveView
 *    holds, and zeroes them afterwards. We leave them exactly as LiveView set them.
 */

#include "fio-ml.h"

#define D7L_RD_CHAN     48
#define D7L_WR_CHAN     17
#define D7L_TH_CHAN     3
#define D7L_TRY_FILE(bpp) ((bpp) == 10 ? "ML/LOGS/LJ10.TRY" : (bpp) == 12 ? "ML/LOGS/LJ12.TRY" : "ML/LOGS/LJ14.TRY")
#define D7L_BIT(bpp)      (1 << ((14 - (bpp)) / 2))     /* 14: 1, 12: 2, 10: 4 */
#define D7L_TEST_LINES  256
#define D7L_THUMB_SIZE  (160 * 1024)            /* 2080x1164 needs 145K */

struct d7l_mem { uint32_t addr; uint32_t size; };

/* argument of e01a4c02 */
struct d7l_res
{
    uint32_t rd_chan, wr_chan, th_chan;
    uint32_t *lock_ids; uint32_t lock_count;    /* 0: we do the locking */
    uint32_t *shmem_table; uint32_t shmem_count;/* count 0: ports not touched */
    uint32_t mode;                              /* 0 = full raw */
    uint32_t thumb_crop;                        /* 1 = like Canon */
};

/* argument of e01a56dc */
struct d7l_args
{
    uint32_t xa, xb, xn, ya, yb, yn;            /* one slice: xa*xn+xb by ya*yn+yb */
    uint32_t src;
    uint32_t src_width, src_x, src_y;           /* pixels */
    uint32_t depth;                             /* 2 = 14 bit, 1 = 12 bit; Canon asserts on 0 = 10 bit */
    uint32_t thumb;
    uint32_t unused;
    uint32_t mem_count;
    struct d7l_mem *mem;
    uint32_t width, height;
    uint32_t thumb_x, thumb_y, thumb_w, thumb_h;
    uint32_t thumb_scale;                       /* 4: divide by 10 */
    uint32_t bayer;
    uint32_t *huffman;
};

static void (*d7l_set_res)(struct d7l_res *);
static void (*d7l_power_on)(void);
static void (*d7l_setup)(struct d7l_args *);
static void (*d7l_start)(void);
static void (*d7l_stop)(void);
static void (*d7l_power_off)(void);
static void (*d7l_load_huffman)(uint32_t *dst, const void *src);
static void (*d7l_unpack_mode)(uint32_t unit, const void *mode);
static void (*d7l_dma_size)(uint32_t chan, const int *size);
static void (*d7l_dma_addr)(uint32_t chan, uint32_t addr);
static volatile uint32_t *d7l_state;            /* Canon's encoder state, 28 words */

static struct semaphore *d7l_sem;
static struct LockEntry *d7l_lock;
static uint32_t d7l_huffman[4][24];             /* see D7L_TAB_*; read by CPU only */
enum { D7L_TAB_CANON, D7L_TAB_PERM, D7L_TAB_OWN, D7L_TAB_10 };

/* how to run the encoder */
struct d7l_mode
{
    uint8_t depth;      /* input: 2 = 14 bit, 1 = 12 bit, 0 = 10 bit (set up by us, Canon asserts) */
    uint8_t prec;       /* precision in the JPEG header: 14 or 12 */
    uint8_t shift;      /* 0xE for 14 bit; Canon writes 0xA for 12 bit; high nibble of 0xD0013064 */
    uint8_t table;
};
static const struct d7l_mode d7l_mode14 = { 2, 14, 0xE, D7L_TAB_CANON };
/* 12 bit in, shift A, JPEG precision left at 14: exact on 200D (checked on camera and PC).
 * Never set precision 12: JPEG core error 41c001c, and after a few of those the encoder hangs.
 * Shift E gives the pixels times 4, shift C times 16. */
static const struct d7l_mode d7l_mode12 = { 1, 14, 0xA, D7L_TAB_OWN };
/* 10 bit: shift found on camera, checked on the PC. 8 gives the pixels times 16, A times 4, 6 times 2. */
static const struct d7l_mode d7l_mode10 = { 0, 14, 0x2, D7L_TAB_10 };
static struct d7l_mem d7l_out;                  /* used from interrupts, must be static */
static uint8_t *d7l_thumb;
static volatile uint32_t d7l_status, d7l_size;
static int d7l_ready;
static int d7l_failed;                          /* bits as in d7l_tested */
static int d7l_tested;                          /* bit 0: 14 bit, bit 1: 12 bit, bit 2: 10 bit */
static int d7l_src_bpp = 14, d7l_out_bpp = 14;

/* 16 counts, 15 values, padding; twice, once per component. Same layout as Canon's at e0a630ec.
 * Canon's table fits 14 bit. For 12 bit, from real 200D frames (clean to noisy), about 15% smaller:
 *  PERM: Canon's code lengths, values reordered
 *  OWN:  best lengths up to 10 */
#define D7L_VALUES 4,3,5,2,1,6,0,7,8,9,10,12,11,13,14, 0
#define D7L_PAD    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
#define D7L_PERM   0,1,4,2,3,1,1,1,1,1,0,0,0,0,0,0, D7L_VALUES, D7L_PAD
#define D7L_OWN    0,2,3,1,1,1,1,0,1,5,0,0,0,0,0,0, D7L_VALUES, D7L_PAD
static const uint8_t d7l_table_perm[96] __attribute__((aligned(4))) = { D7L_PERM, D7L_PERM };
/* 10 bit: optimal lengths for the same frames, 24-29 MB/s at 1080p25 */
#define D7L_T10    0,3,1,1,1,1,0,2,1,5,0,0,0,0,0,0, 2,1,3,0,4,5,6,7,8,9,10,11,12,13,14, 0, D7L_PAD
static const uint8_t d7l_table_10[96]   __attribute__((aligned(4))) = { D7L_T10, D7L_T10 };
static const uint8_t d7l_table_own[96]  __attribute__((aligned(4))) = { D7L_OWN, D7L_OWN };

extern uint32_t get_shamem_base_addr(void);

static void d7l_done_cbr(void *ctx, uint32_t status, uint32_t size, uint32_t unused)
{
    d7l_status = status;
    d7l_size = size;
    give_semaphore(d7l_sem);
}

/* on the card while a bit depth is tried for the first time; still there at the next start: the camera froze */
static void d7l_mark(int bpp)
{
    FILE *f = FIO_CreateFile(D7L_TRY_FILE(bpp));
    if (!f) return;
    FIO_WriteFile(f, "try\n", 4);
    FIO_CloseFile(f);
}

#include "lossless_d7_huff.c"

static int d7l_init(void)
{
    if (!is_camera("200D", "1.0.1")) return 0;

    /* first compressions of an earlier session never came back: leave that bit depth
     * alone for this boot, the other one still works */
    for (int bpp = 10; bpp <= 14; bpp += 2)
    {
        if (!is_file(D7L_TRY_FILE(bpp))) continue;
        FIO_RemoveFile(D7L_TRY_FILE(bpp));
        d7l_failed |= D7L_BIT(bpp);
    }

    d7l_set_res      = (void *) 0xe01a4c03;
    d7l_power_on     = (void *) 0xe01a4cef;
    d7l_setup        = (void *) 0xe01a56dd;
    d7l_start        = (void *) 0xe01a57ed;
    d7l_stop         = (void *) 0xe01a5849;
    d7l_power_off    = (void *) 0xe01a4d49;
    d7l_load_huffman = (void *) 0xe01fd2c5;
    d7l_unpack_mode  = (void *) 0xe016fa51;
    d7l_dma_size     = (void *) 0xe04266a8;     /* ARM */
    d7l_dma_addr     = (void *) 0xe04266b0;     /* ARM */
    d7l_state        = (void *) 0x32364;

    /* What Canon locks for this path, minus the ports LiveView holds (0x340000/1/e/f).
     * Makes us wait for Canon's own photo compression, and the other way around. */
    static uint32_t ids[] = {
        0x320022, 0x320003, 0x32000c, 0x26000b, 0x260084, 0x260085,
        0x260029, 0x260036, 0x0f0000, 0x0e0000, 0x1b0000, 0x26003a,
    };
    d7l_lock = CreateResLockEntry(ids, COUNT(ids));
    d7l_sem = create_named_semaphore("d7l_sem", SEM_CREATE_LOCKED);
    d7l_load_huffman(d7l_huffman[0], (void *) 0xe0a630ec);
    d7l_load_huffman(d7l_huffman[D7L_TAB_PERM], d7l_table_perm);
    d7l_load_huffman(d7l_huffman[D7L_TAB_OWN], d7l_table_own);
    d7l_load_huffman(d7l_huffman[D7L_TAB_10], d7l_table_10);

    /* mlv_lite takes nearly all memory later, so get this one now */
    d7l_thumb = fio_malloc(D7L_THUMB_SIZE);

    d7l_ready = d7l_lock && d7l_sem && d7l_thumb;
    if (d7l_ready) dyn_init();
    return d7l_ready;
}

/* returns compressed size, negative on error */
static int d7l_compress(uint32_t dst, uint32_t dst_size, uint32_t src,
                        const struct d7l_mode *mode, uint32_t *huffman,
                        int src_width, int x, int y, int w, int h)
{
    static uint32_t no_ports[2];

    /* thumbnail: 1/10 size, 6 bytes per 2 pixels group as Canon does; content not used */
    int tw = w / 20 * 20;
    int th = h / 20 * 20;
    /* larger frames: take the thumbnail from fewer lines, so it always fits */
    th = MIN(th, D7L_THUMB_SIZE / (tw / 10 * 6) / 2 * 20);

    struct d7l_res res = {
        .rd_chan = D7L_RD_CHAN, .wr_chan = D7L_WR_CHAN, .th_chan = D7L_TH_CHAN,
        .shmem_table = no_ports, .shmem_count = 0,
        .mode = 0, .thumb_crop = 1,
    };

    d7l_out.addr = dst;
    d7l_out.size = dst_size;

    struct d7l_args args = {
        .xb = w, .yb = h,
        .src = src & 0x3FFFFFFF,
        .src_width = src_width, .src_x = x, .src_y = y,
        .depth = mode->depth ? mode->depth : 1,
        .thumb = (uint32_t) d7l_thumb,
        .mem_count = 1, .mem = &d7l_out,
        .width = w, .height = h,
        .thumb_w = tw, .thumb_h = th, .thumb_scale = 4,
        .huffman = huffman ? huffman : d7l_huffman[mode->table],
    };

    if (LockEngineResources(d7l_lock) & 1) return -5;

    /* drop a late completion, if any */
    while (take_semaphore(d7l_sem, 1) == 0);
    d7l_status = 0xFFFFFFFF;
    d7l_size = 0;

    d7l_set_res(&res);
    void *old_cbr = (void *) d7l_state[1];
    uint32_t old_ctx = d7l_state[2];
    d7l_state[1] = (uint32_t) &d7l_done_cbr;
    d7l_state[2] = 0;

    d7l_power_on();
    d7l_setup(&args);
    /* Canon ties shift and JPEG precision to the input depth; allow other combinations.
     * Plain register writes: a second d7l_jpeg_setup would register the interrupt twice. */
    if (mode->prec != (mode->depth == 2 ? 14 : 12))
    {
        *(volatile uint32_t *) 0xD0100084 = 0x200 | mode->prec;     /* e01fcb4a */
    }
    if (mode->depth == 0)
    {
        /* set up as 12 bit above; now the two parts that depend on the input size, as in
         * e01a5436 (unpacker, 0xD006E7AC) and e01a55f8 (read DMA) */
        static const uint8_t unpack10[8] __attribute__((aligned(4))) = { 0 };
        int size[11] = {
            src_width * 10 / 8, (src_width - w) * 10 / 8, 0, -(src_width * (h - 1) * 10 / 8), 0,
            0, w * 10 / 8, 0, h - 1, 0, 0,
        };
        d7l_unpack_mode(5, unpack10);
        d7l_dma_size(D7L_RD_CHAN, size);
        d7l_dma_addr(D7L_RD_CHAN, (src & 0x3FFFFFFF) + (src_width * y + x) * 10 / 8);
    }
    if (mode->shift != (mode->depth == 2 ? 0xE : 0xA))
    {
        uint32_t reg = (mode->shift << 8) | 8;
        MEM(get_shamem_base_addr() + 0x13064) = reg;
        *(volatile uint32_t *) 0xD0013064 = reg;
    }

    d7l_start();
    int err = take_semaphore(d7l_sem, 500);

    /* which of read=1 jpeg=2 write=4 thumbnail=8 finished, before cleanup */
    uint32_t mask = d7l_state[11];
    uint32_t jpeg_size = d7l_state[6];

    d7l_stop();
    d7l_state[1] = (uint32_t) old_cbr;
    d7l_state[2] = old_ctx;
    d7l_power_off();
    UnLockEngineResources(d7l_lock);

    if (err)
    {
        d7l_status = mask;
        d7l_size = jpeg_size;
        return -2;
    }
    if (d7l_status == 2) return -6;                     /* did not fit */
    if (d7l_status != 0) return -7;
    if ((MEM(UNCACHEABLE(dst)) & 0xFFFF) != 0xD8FF) return -3;
    return d7l_size;
}

/* copy pixels between packed raw buffers (16-bit words, first pixel in the high bits), dropping low bits */
static void d7l_repack(uint16_t *dst, int dst_bpp, const uint16_t *src, int src_bpp, int count)
{
    uint32_t in = 0, out = 0;
    int in_bits = 0, out_bits = 0;
    for (int i = 0; i < count; i++)
    {
        if (in_bits < src_bpp)
        {
            in = (in << 16) | *src++;
            in_bits += 16;
        }
        in_bits -= src_bpp;
        uint32_t p = (in >> in_bits) & ((1 << src_bpp) - 1);
        out = (out << dst_bpp) | (p >> (src_bpp - dst_bpp));
        out_bits += dst_bpp;
        if (out_bits >= 16)
        {
            out_bits -= 16;
            *dst++ = out >> out_bits;
        }
    }
}

static const struct d7l_mode *d7l_mode_for(int bpp)
{
    return bpp == 10 ? &d7l_mode10 : bpp == 12 ? &d7l_mode12 : &d7l_mode14;
}

/* Once per boot and bit depth: compress a still copy of a few lines before the first full frame.
 * This runs in compress_task, same priority as Canon's Epp and LvDev, above most others: never
 * keep the CPU busy here. Decoding the output on camera did, for a second or two, and LiveView's
 * event queue overflowed (assert Evf/EvfState.c:601, or a freeze). Whole frames are checked on the PC. */
static void d7l_selftest(uint32_t dst, uint32_t dst_size, uint32_t src, int src_bpp, int bpp,
                         int src_width, int x, int y, int w, int h)
{
    int lines = MIN(h / 4, D7L_TEST_LINES) & ~1;
    int pitch = w * bpp / 8;
    int size = pitch * lines;

    /* No free memory while raw video is on. The frame slot is large enough for both:
     * compressed output at the start, still copy of the source in the second half. */
    uint8_t *copy = (uint8_t *) UNCACHEABLE(dst) + ((dst_size / 2 + 4095) & ~4095);
    if (size > (int)(dst_size / 2) - 4096 || lines < 16) return;
    for (int i = 0; i < lines; i++)
    {
        d7l_repack((uint16_t *)(copy + i * pitch), bpp,
            (uint16_t *)((uint8_t *) UNCACHEABLE(src) + (src_width * (y + i) + x) * src_bpp / 8), src_bpp, w);
        if (i % 16 == 15) msleep(10);
    }

    d7l_mark(bpp);
    int ret = d7l_compress(dst, (uint32_t) size & ~4095, (uint32_t) copy, d7l_mode_for(bpp), 0,
                           w, 0, 0, w, lines);


    /* -6 is not a malfunction, just incompressible input */
    if (ret < 0 && ret != -6)
    {
        d7l_failed |= D7L_BIT(bpp);
        FIO_RemoveFile(D7L_TRY_FILE(bpp));
    }
}

/* src_bpp: what is in the raw buffer now; out_bpp: what the frame slots are sized for.
 * They differ in standby, where the raw stream stays at 14 bit. */
void lossless_set_bpp(int src_bpp, int out_bpp)
{
    d7l_src_bpp = src_bpp;
    d7l_out_bpp = out_bpp;
}

static int d7l_compress_rectangle(struct memSuite *dst_suite, void *src,
                                  int src_width, int src_x, int src_y, int width, int height)
{
    int bpp = d7l_src_bpp;
    int out_bpp = d7l_out_bpp;

    if (!d7l_ready) return -1;
    if (bpp != 14 && bpp != 12 && bpp != 10) return -1;
    if (out_bpp != 14 && out_bpp != 12 && out_bpp != 10) return -1;

    /* same limit as max_frame_size in mlv_lite, always inside the frame slot */
    uint32_t dst = (uint32_t) GetMemoryAddressOfMemoryChunk(GetFirstChunkFromSuite(dst_suite));
    uint32_t dst_size = (width * height * out_bpp / 8) & ~4095;
    if (dst_size > 10*1024*1024) dst_size = (dst_size / 100 * 85) & ~4095;
    dst_size -= 4096;   /* the frame header shifts dst by 64 bytes */
    int x = src_x / 8 * 8;
    int y = src_y / 2 * 2;

    /* 12 bit failing must not take 14 bit down with it */
    int test_bpp = MIN(bpp, out_bpp);
    int test_bit = D7L_BIT(test_bpp);
    int src_bit  = D7L_BIT(bpp);
    if (d7l_failed & (test_bit | src_bit))
    {
        NotifyBox(2000, "%d-bit lossless is off", test_bpp);
        return -1;
    }
    int first = !(d7l_tested & test_bit);
    if (first)
    {
        d7l_tested |= test_bit;
        d7l_selftest(dst, dst_size, (uint32_t) src, bpp, test_bpp, src_width, x, y, width, height);
        if (d7l_failed & (test_bit | src_bit)) return -1;
    }

    /* measured table if there is one for this bit depth, else the fixed one */
    uint32_t *huffman = dyn_table_for(bpp);
    dyn_offer_frame(src, src_width, x, y, width, height, bpp, out_bpp);

    int ret = d7l_compress(dst, dst_size, (uint32_t) src,
        d7l_mode_for(bpp), huffman, src_width, x, y, width, height);
    for (int i = 0; i < 2 && (ret == -3 || ret == -7); i++)
    {
        /* one bad frame is not a dead encoder */
        if (huffman)
        {
            /* do not let a measured table spoil a recording: fixed ones until restart */
            dyn_broken = 1;
            huffman = 0;
        }
        ret = d7l_compress(dst, dst_size, (uint32_t) src,
            d7l_mode_for(bpp), huffman, src_width, x, y, width, height);
    }

    if (first)
    {
        /* the camera survived a full frame too */
        FIO_RemoveFile(D7L_TRY_FILE(test_bpp));
    }

    if (ret < 0 && ret != -6)
    {
        /* do not keep hitting hardware that did not answer */
        d7l_failed |= src_bit;
    }
    return ret;
}
