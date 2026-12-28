/* Digital stabilization: from Vecky's motion vectors to the shift of a frame. No camera code in here, so that
 * tools/200d/test_stabilize.c can run it on a computer with logs from the camera. Positions are in 1/128 pixel.
 * Tables made by tools/200d/make_stabilize.py, logarithms in 1/64. */
#define STAB_BLOCKS     30              /* the hardware gives 5 rows of 6 */
#define STAB_BAD        6000            /* 6080 is the end of the search range */
#define STAB_ENOUGH     (5 * 64)        /* log likelihood */
#define STAB_LIMIT_X    (60 * 128)      /* the picture has clean edges at least up to here */
#define STAB_LIMIT_Y    (60 * 128)

struct stab_motion { int x, y, weight; };
struct stab_state { int x, y, missed; };    /* the motion before, frames without a result since then */
struct stab_axis { int error; };            /* what is left of the shake, 1/256 of a unit */

/* by quality: how often such a block is right, p. ln(p / (1 - p)) and ln(1 - p) */
static const int16_t stab_hit[16]  = { 48, -26, -122, -122, 0, -26, -128, -128, -26, -54, -141, -141, -21, -54, -212, 0 };
static const int16_t stab_miss[16] = { -73, -33, -9, -9, -44, -33, -8, -8, -33, -23, -7, -7, -35, -23, -2, 0 };
/* ln(1 + e^x), x = -6 ... 6 in steps of 1/4 */
static const int16_t stab_soft_table[] = { 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 2, 2, 3, 4, 5, 6, 8, 10, 13, 16, 20, 25, 30, 37, 44, 53, 62, 73, 84, 96, 109, 122, 136, 150, 165, 180, 195, 210, 226, 241, 257, 273, 289, 305, 320, 336, 352, 368, 384 };
/* how close right blocks are to each other: 0.6 pixels + 5% of the speed. By speed, steps of 4 pixels. */
static const int16_t stab_density[] = { 511, 479, 453, 432, 413, 397, 383, 370, 358, 348, 338, 329, 320, 312, 305, 298, 291, 284 };
/* how close the motion is to the one before, by the number of missed frames */
static const int16_t stab_prior[5] = { 428, 357, 311, 277, 251 };

static inline int stab_abs(int a) { return a < 0 ? -a : a; }

static inline int stab_soft(int x)
{
    x += 6 * 64;
    if (x <= 0) return 0;
    if (x >= 12 * 64) return x - 6 * 64;
    int i = x >> 4, part = x & 15;
    return stab_soft_table[i] + (stab_soft_table[i + 1] - stab_soft_table[i]) * part / 16;
}

/* Every block votes for the motion near its own, as strongly as its quality is worth. The motion with the best sum of
 * votes and with the smallest jump from the frame before wins. words: 2 for each block, as the hardware has them. */
static struct stab_motion stab_measure(const uint32_t *words, struct stab_state *state)
{
    int x[STAB_BLOCKS], y[STAB_BLOCKS], q[STAB_BLOCKS], count = 0;
    struct stab_motion best = { 0, 0, -1000000 };
    int expected_x = state->x * 6 / 10, expected_y = state->y * 6 / 10;
    int missed = state->missed < 4 ? state->missed : 4;
    int far = (4 + 3 * missed) * 128;
    for (int i = 0; i < STAB_BLOCKS; i++)
    {
        uint32_t v = words[i * 2];
        /* the picture moves against the vector */
        x[count] = -((int32_t) (v << 18) >> 18);
        y[count] = -((int32_t) (v << 4) >> 18);
        q[count] = v >> 28;
        if (q[count] != 15 && stab_abs(x[count]) < STAB_BAD && stab_abs(y[count]) < STAB_BAD) count++;
    }
    for (int i = 0; i < count; i++)
    {
        /* length of the vector, at most 6% wrong */
        int ax = stab_abs(x[i]), ay = stab_abs(y[i]);
        int speed = ax > ay ? ax + ay * 3 / 8 : ay + ax * 3 / 8;
        int spread = 77 + speed / 20;
        int density = stab_density[speed / 512 < 17 ? speed / 512 : 17];
        int sum_x = 0, sum_y = 0, sum = 0, votes = 0;
        for (int j = 0; j < count; j++)
        {
            int dx = stab_abs(x[i] - x[j]), dy = stab_abs(y[i] - y[j]);
            votes += stab_miss[q[j]];
            if (dx > spread * 5 || dy > spread * 5) continue;
            int distance = (dx * dx + dy * dy) * 4 / (spread * spread / 8);     /* half the square, 1/64 */
            votes += stab_soft(stab_hit[q[j]] + density - distance);
            if (distance > 200) continue;   /* 2.5 times the spread */
            static const uint8_t p[16] = { 174, 102, 33, 33, 128, 102, 31, 31, 102, 77, 26, 26, 108, 77, 9, 0 };
            int w = p[q[j]];
            sum_x += x[j] * w;
            sum_y += y[j] * w;
            sum += w;
        }
        int dx = stab_abs(x[i] - expected_x) * 16 / far, dy = stab_abs(y[i] - expected_y) * 16 / far;
        votes += stab_soft(stab_prior[missed] - (dx * dx + dy * dy) / 8) - 147;
        if (votes > best.weight) best = (struct stab_motion) { sum_x / sum, sum_y / sum, votes };
    }
    if (best.weight < STAB_ENOUGH)
    {
        /* too blurred: it probably went on, a bit */
        best = (struct stab_motion) { expected_x * 6 / 10, expected_y * 6 / 10, 0 };
        state->missed++;
    }
    else state->missed = 0;
    state->x = best.x;
    state->y = best.y;
    return best;
}

/* newest: motion of the frame after the one to shift. Returns how far this one is from the smooth path. */
static int stab_step(struct stab_axis *a, int newest, int limit)
{
    int full = limit * 256;
    a->error += newest * 256;
    /* follow slowly, but faster close to the edge: that is a pan, not a shake */
    int used = stab_abs(a->error) / limit;      /* 256: at the limit */
    if (used > 256) used = 256;
    int over = used > 192 ? used - 192 : 0;     /* 0...64 */
    int pull = 20 + 102 * over * over / 64 * over / 4096;   /* 1/1024: 2% to 12% */
    a->error -= a->error / 1024 * pull;
    if (a->error > full + full / 2) a->error = full + full / 2;
    if (a->error < -full - full / 2) a->error = -full - full / 2;
    int s = a->error / 256 - newest;
    return s > limit ? limit : s < -limit ? -limit : s;
}
