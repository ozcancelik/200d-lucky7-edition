/* Huffman tables measured from the image. Included by lossless_d7.c.
 *
 * Taken from our 5D3 / EOS M build (crop mood, mlv_lite, docs/LJ92_DYNAMIC_HUFFMAN.md): sample
 * 1/8 of the lines every few frames, build the best table, use it if at least 1% smaller.
 * Different here: any bit depth, and the table goes to the encoder as an argument with each
 * frame, so nothing of Canon's is overwritten and photos keep Canon's table.
 *
 * The measuring runs in its own low-priority task, never in compress_task. */

#define DYN_PERIOD  8       /* frames */
#define DYN_NSYM    15      /* difference sizes 0..14 */
#define DYN_MAXLEN  10      /* like Canon's table; the all-ones code stays unused */

static int dyn_enabled = 1;
static int dyn_broken;                      /* a frame failed with a measured table */
static uint32_t dyn_tables[2][24];          /* encoder format; one in use, one for the task */
static int dyn_table_bpp[2];                /* bit depth each one was measured for, 0 = none */
static volatile int dyn_use;                /* slot in use, changed by compress_task only */
static volatile int dyn_pending;            /* the other slot is ready */
static uint8_t dyn_len[2][DYN_NSYM];        /* code lengths of each slot */

/* last frame given to the encoder, sampled by the task */
static struct { void * volatile src; int src_width, x, y, w, h, src_bpp, out_bpp; volatile uint32_t count; } dyn_frame;

static inline int dyn_size(int d)
{
    if (d < 0) d = -d;
    return d ? 32 - __builtin_clz(d) : 0;
}

/* Differences as the encoder sees them: same color, 2 pixels to the left. count is a multiple of 8.
 * shift: standby frames are 14 bit, the recording may be 12 or 10. */
static void dyn_hist_row(const uint16_t *row, int count, int bpp, int shift, uint32_t *hist)
{
    uint32_t in = 0, mask = (1 << bpp) - 1;
    int bits = 0, even = 0, odd = 0;
    for (int i = 0; i < count; i++)
    {
        if (bits < bpp)
        {
            in = (in << 16) | *row++;
            bits += 16;
        }
        bits -= bpp;
        int p = ((in >> bits) & mask) >> shift;
        if (i >= 2) hist[dyn_size(p - even)]++;
        even = odd;
        odd = p;
    }
}

/* code lengths of a 31-byte table (16 counts, 15 values) */
static void dyn_lengths(const uint8_t *table, uint8_t *len)
{
    memset(len, 0, DYN_NSYM);
    int k = 16;
    for (int l = 1; l <= 16; l++)
        for (int j = 0; j < table[l - 1] && k < 31; j++, k++)
            if (table[k] < DYN_NSYM) len[table[k]] = l;
}

static uint64_t dyn_cost(const uint32_t *hist, const uint8_t *len)
{
    uint64_t bits = 0;
    for (int s = 0; s < DYN_NSYM; s++)
    {
        if (!hist[s]) continue;
        if (!len[s]) return ~0ull;
        bits += (uint64_t) hist[s] * (len[s] + s);
    }
    return bits;
}

/* Length-limited Huffman (package-merge): 15 symbols plus a phantom with the smallest weight,
 * which takes the all-ones code. Every symbol gets a code. Returns 1 if the result is valid. */
static int dyn_build(const uint32_t *hist, uint8_t *table)
{
    enum { N = DYN_NSYM + 1 };
    struct item { uint32_t w; uint8_t c[N]; };
    static struct item leaves[N], cur[2 * N], nxt[2 * N], pk[N];

    for (int i = 0; i < N; i++)
    {
        memset(leaves[i].c, 0, N);
        leaves[i].c[i] = 1;
        leaves[i].w = (i < DYN_NSYM) ? hist[i] + 1 : 0;
    }
    for (int i = 1; i < N; i++)
    {
        struct item t = leaves[i];
        int j = i - 1;
        while (j >= 0 && leaves[j].w > t.w) { leaves[j + 1] = leaves[j]; j--; }
        leaves[j + 1] = t;
    }

    int ncur = N;
    memcpy(cur, leaves, sizeof(leaves));
    for (int level = 1; level < DYN_MAXLEN; level++)
    {
        int npk = 0;
        for (int i = 0; i + 1 < ncur; i += 2, npk++)
        {
            pk[npk].w = cur[i].w + cur[i + 1].w;
            for (int s = 0; s < N; s++) pk[npk].c[s] = cur[i].c[s] + cur[i + 1].c[s];
        }
        int a = 0, b = 0, m = 0;
        while (a < N || b < npk)
        {
            if (b >= npk || (a < N && leaves[a].w <= pk[b].w)) nxt[m++] = leaves[a++];
            else nxt[m++] = pk[b++];
        }
        ncur = m;
        memcpy(cur, nxt, m * sizeof(struct item));
    }

    uint8_t len[N];
    memset(len, 0, sizeof(len));
    for (int i = 0; i < 2 * N - 2; i++)
        for (int s = 0; s < N; s++) len[s] += cur[i].c[s];

    int kraft = 0, longest = 0;
    for (int s = 0; s < N; s++)
    {
        if (len[s] < 1 || len[s] > DYN_MAXLEN) return 0;
        kraft += 1 << (DYN_MAXLEN - len[s]);
        longest = MAX(longest, len[s]);
    }
    if (kraft != (1 << DYN_MAXLEN) || len[N - 1] != longest) return 0;

    memset(table, 0, 31);
    int k = 16;
    for (int l = 1; l <= DYN_MAXLEN; l++)
        for (int s = 0; s < DYN_NSYM; s++)
            if (len[s] == l) { table[l - 1]++; table[k++] = s; }
    return k == 31;
}

static const uint8_t *dyn_fixed_table(int bpp)
{
    return bpp == 10 ? d7l_table_10 : bpp == 12 ? d7l_table_own : (const uint8_t *) 0xe0a630ec;
}

/* compress_task, right before a frame: 0 = use the fixed table */
static uint32_t *dyn_table_for(int bpp)
{
    if (dyn_pending)
    {
        dyn_use = !dyn_use;
        dyn_pending = 0;
    }
    if (dyn_enabled && !dyn_broken && dyn_table_bpp[dyn_use] == bpp) return dyn_tables[dyn_use];
    return 0;
}

static void dyn_offer_frame(void *src, int src_width, int x, int y, int w, int h, int src_bpp, int out_bpp)
{
    dyn_frame.src_width = src_width;
    dyn_frame.x = x;
    dyn_frame.y = y;
    dyn_frame.w = w;
    dyn_frame.h = h;
    dyn_frame.src_bpp = src_bpp;
    dyn_frame.out_bpp = MIN(src_bpp, out_bpp);
    dyn_frame.src = src;
    dyn_frame.count++;
}

static void dyn_measure(void)
{
    static uint16_t row[4096 * 14 / 16];
    static uint8_t raw_table[96] __attribute__((aligned(4)));
    uint32_t hist[DYN_NSYM];
    uint8_t table[31], len[DYN_NSYM], cur_len[DYN_NSYM];

    uint8_t *src = (uint8_t *) UNCACHEABLE(dyn_frame.src);
    int bpp = dyn_frame.src_bpp, out_bpp = dyn_frame.out_bpp;
    int pitch = dyn_frame.src_width * bpp / 8;
    int offset = dyn_frame.y * pitch + dyn_frame.x * bpp / 8;
    int w = MIN(dyn_frame.w, 4096) & ~7;
    int h = dyn_frame.h & ~1;
    if (w < 16 || h < 2) return;

    memset(hist, 0, sizeof(hist));

    /* both kinds of Bayer line; the source may be overwritten meanwhile, only the statistics notice */
    for (int y = 0; y < h; y += 16)
    {
        for (int i = 0; i < 2; i++)
        {
            memcpy(row, src + offset + (y + i) * pitch, w * bpp / 8);
            dyn_hist_row(row, w, bpp, bpp - out_bpp, hist);
        }
        if (y % 256 == 240) msleep(10);
    }

    if (!dyn_build(hist, table)) return;
    dyn_lengths(table, len);

    /* compare with what this bit depth uses now */
    if (dyn_table_bpp[dyn_use] == out_bpp) memcpy(cur_len, dyn_len[dyn_use], sizeof(cur_len));
    else dyn_lengths(dyn_fixed_table(out_bpp), cur_len);

    if (dyn_cost(hist, len) * 100 < dyn_cost(hist, cur_len) * 99)
    {
        int slot = !dyn_use;
        memset(raw_table, 0, sizeof(raw_table));
        memcpy(raw_table, table, 31);
        memcpy(raw_table + 48, table, 31);
        d7l_load_huffman(dyn_tables[slot], raw_table);
        memcpy(dyn_len[slot], len, sizeof(len));
        dyn_table_bpp[slot] = out_bpp;
        dyn_pending = 1;
    }
}

static void dyn_task(void *unused)
{
    uint32_t last = 0;
    int last_bpp = 0;
    while (1)
    {
        msleep(50);
        if (!dyn_enabled || dyn_broken || dyn_pending || !dyn_frame.src) continue;

        /* standby compresses one frame every 2 seconds: measure each, so a recording starts with a good table */
        uint32_t count = dyn_frame.count;
        if (count == last) continue;
        if (dyn_frame.src_bpp == last_bpp && dyn_frame.src_bpp == dyn_frame.out_bpp && count - last < DYN_PERIOD) continue;
        last = count;
        last_bpp = dyn_frame.src_bpp;
        dyn_measure();
    }
}

static void dyn_init(void)
{
    if ((uint32_t) task_create("d7l_huff", 0x1D, 0x1000, dyn_task, 0) & 1)
    {
        dyn_broken = 1;
    }
}

void lossless_set_dynamic(int enabled)
{
    dyn_enabled = enabled;
}
