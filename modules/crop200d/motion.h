/* How far a 1x3 picture moved since the one before, from the picture itself. No camera code in here, so that
 * tools/200d/test_motion.c can run it on a computer with frames of real clips.
 * Three vertical and three horizontal strips are added up to one line each, and each line is compared with the same one
 * of the frame before. Results are in 1/128 pixel of the picture. */
#define MO_WIDTH        1920
#define MO_LINES        2280                    /* at most, see mo_lines */
#define MO_BANDS        3
#define MO_FIRST        2                       /* words left out at each side: then the others are at multiples of 32 bytes */
#define MO_X            (MO_WIDTH / 2 - 16)     /* two pixels together, as they are in one word: U Y V Y */
#define MO_Y_STEP       4
#define MO_Y            (MO_LINES / MO_Y_STEP)
#define MO_ROWS         8                       /* rows per band for x */
#define MO_BLOCKS       2                       /* blocks of 8 words per band and row for y */
#define MO_RANGE        30                      /* +-60 pixels, +-120 lines */
#define MO_SMOOTH       41

static int mo_lines = MO_LINES;                 /* of the picture that is measured */
struct motion_lines { int16_t x[MO_BANDS][MO_X], y[MO_BANDS][MO_Y]; };
struct motion { int x, y, good; };              /* good: strips that could be compared, 0 to 6 */

/* The picture is in memory without cache. Reading single words from it takes so long that Canon's LiveView tasks do not
 * get the processor any more: v35 crashed that way. 8 words at once take about as long as one. */
#ifdef __arm__
#define MO_FAST __attribute__((optimize("O2")))
static inline void mo_read_block(uint32_t *to, const uint32_t *from)
{
    asm volatile("ldmia %1, {r4-r11}\n stmia %0, {r4-r11}\n" : : "r" (to), "r" (from)
        : "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "memory");
}
#else
#define MO_FAST
static inline void mo_read_block(uint32_t *to, const uint32_t *from) { memcpy(to, from, 32); }
#endif

static inline int mo_pair(uint32_t w) { return ((w >> 8) & 0xff) + (w >> 24); }

/* only changes along the line count, not brightness */
MO_FAST static void mo_high_pass(int16_t *p, int n)
{
    static int16_t in[MO_X];
    int half = MO_SMOOTH / 2, sum = 0;
    memcpy(in, p, n * sizeof(p[0]));
    for (int i = -half; i <= half; i++) sum += in[i < 0 ? 0 : i];
    for (int i = 0; i < n; i++)
    {
        p[i] = in[i] - sum / MO_SMOOTH;
        int out = i - half, next = i + half + 1;
        sum += in[next < n ? next : n - 1] - in[out < 0 ? 0 : out];
    }
}

/* first: first pixel of the picture; pitch in bytes */
MO_FAST static void motion_read(struct motion_lines *m, const uint8_t *first, int pitch)
{
    static uint32_t line[MO_X];
    memset(m, 0, sizeof(*m));
    for (int b = 0; b < MO_BANDS; b++)
    {
        for (int r = 0; r < MO_ROWS; r++)
        {
            const uint32_t *row = (const uint32_t *) (first + (mo_lines * b / MO_BANDS + r * (mo_lines / MO_BANDS / MO_ROWS)) * pitch) + MO_FIRST;
            for (int i = 0; i < MO_X; i += 8) mo_read_block(line + i, row + i);
            for (int i = 0; i < MO_X; i++) m->x[b][i] += mo_pair(line[i]);
        }
        mo_high_pass(m->x[b], MO_X);
    }
    int rows = mo_lines / MO_Y_STEP;
    for (int i = 0; i < rows; i++)
    {
        const uint32_t *row = (const uint32_t *) (first + i * MO_Y_STEP * pitch) + MO_FIRST;
        for (int b = 0; b < MO_BANDS; b++)
        {
            int sum = 0;
            for (int k = 0; k < MO_BLOCKS; k++)
            {
                /* the middle of each part of the row */
                mo_read_block(line, row + ((b * MO_BLOCKS + k) * 2 + 1) * MO_X / (2 * MO_BANDS * MO_BLOCKS) / 8 * 8);
                for (int j = 0; j < 8; j++) sum += mo_pair(line[j]);
            }
            m->y[b][i] = sum;
        }
    }
    for (int b = 0; b < MO_BANDS; b++) mo_high_pass(m->y[b], rows);
}

MO_FAST static uint32_t mo_difference(const int16_t *a, const int16_t *b, int n, int d, int step)
{
    uint32_t sum = 0;
    const int16_t *p = a + MO_RANGE, *q = b + d;
    for (int i = 0; i < n - 2 * MO_RANGE; i += step) { int v = p[i] - q[i]; sum += v < 0 ? -v : v; }
    return sum * step / 64;
}

/* 1/128 of a step; returns how clear the result is: 256 * average difference / smallest difference.
 * First every second distance with a quarter of the samples, then the ones around the best. */
static int mo_compare(const int16_t *a, const int16_t *b, int n, int *result)
{
    uint32_t least = 0xffffffff, total = 0, e[7];
    int best = 0;
    for (int d = 0; d <= 2 * MO_RANGE; d += 2)
    {
        uint32_t sum = mo_difference(a, b, n, d, 4);
        total += sum;
        if (sum < least) { least = sum; best = d; }
    }
    if (best < 4 || best > 2 * MO_RANGE - 4) return 0;
    int first = best - 3;
    best = 1;
    for (int i = 0; i < 7; i++) e[i] = mo_difference(a, b, n, first + i, 2);
    for (int i = 2; i < 6; i++) if (e[i] < e[best]) best = i;
    int l = e[best - 1], c = e[best], r = e[best + 1];
    int side = (l > r ? l : r) - c;
    *result = (first + best - MO_RANGE) * 128 + (side > 0 ? (l - r) * 64 / side : 0);
    return total / (MO_RANGE + 1) * 256 / (c + 1);
}

/* the middle one of the clear results */
static int mo_axis(const int16_t *a, const int16_t *b, int stride, int n, int clear, int *good)
{
    int v[MO_BANDS], q[MO_BANDS], count = 0;
    for (int k = 0; k < MO_BANDS; k++)
    {
        int c = mo_compare(a + k * stride, b + k * stride, n, &v[count]);
        if (c < clear) continue;
        q[count++] = c;
    }
    *good += count;
    if (count == 0) return 0;
    if (count == 1) return v[0];
    if (count == 2) return q[0] > q[1] ? v[0] : v[1];
    int low = v[0] < v[1] ? v[0] : v[1], high = v[0] < v[1] ? v[1] : v[0];
    return v[2] < low ? low : v[2] > high ? high : v[2];
}

#define MO_CLEAR        400
static struct motion motion_compare(const struct motion_lines *before, const struct motion_lines *now)
{
    struct motion m = { 0, 0, 0 };
    m.x = mo_axis(before->x[0], now->x[0], MO_X, MO_X, MO_CLEAR, &m.good) * 2;
    m.y = mo_axis(before->y[0], now->y[0], MO_Y, mo_lines / MO_Y_STEP, MO_CLEAR, &m.good) * MO_Y_STEP;
    return m;
}
