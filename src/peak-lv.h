/* Focus peaking for LiveView, 200D: finds the sharp cells (2x2 pixels) of one picture.
 *
 * Every row is used, two pixels per cell, so no thin line is missed. The threshold comes from the histogram of the
 * same picture: no slow regulation from frame to frame. A cell needs a sharp neighbour, noise mostly has none.
 *
 * No camera code here, so it can be tried on a computer with LV.YUV files. */
#ifndef _peak_lv_h_
#define _peak_lv_h_

#include <stdint.h>

#define PEAK_CELLS_X    352             /* 704 pixels, 8 left out on each side */
#define PEAK_CELLS_Y    240
#define PEAK_MAX        127             /* sharpness is stored in half units, 7 bits */
#define PEAK_MIN_THR    8               /* never mark anything weaker */
#define PEAK_STRIDE     (PEAK_CELLS_X + 8)

struct peak_map
{
    uint8_t cells[PEAK_CELLS_Y + 2][PEAK_STRIDE];       /* one empty cell around the picture (4 at the left) */
    uint8_t luma[4][PEAK_CELLS_X * 2 + 4];              /* the last rows; one pixel more on each side, 2 at the left */
    uint32_t histogram[PEAK_MAX + 1];
};

/* one row of UYVY, not cached: read in blocks of 32 bytes */
static inline void peak_read_row(const uint8_t * src, uint8_t * luma)
{
    const uint32_t * s = (const uint32_t *) (src - 4);
    uint16_t * d = (uint16_t *) luma;
    for (int i = 0; i < (PEAK_CELLS_X * 2 + 8) / 16; i++)
    {
        uint32_t w[8];
        #ifdef __arm__
        asm volatile (
            "ldmia %0!, {r3, r4, r5, r6, r8, r9, r10, r12}\n"
            "stmia %1, {r3, r4, r5, r6, r8, r9, r10, r12}\n"
            : "+r" (s) : "r" (w) : "r3", "r4", "r5", "r6", "r8", "r9", "r10", "r12", "memory");
        #else
        for (int j = 0; j < 8; j++) w[j] = *s++;
        #endif
        for (int j = 0; j < 8; j++) *d++ = ((w[j] >> 8) & 0xFF) | ((w[j] >> 16) & 0xFF00);
    }
    /* the rest: 8 pixels less than a block */
    for (int i = 0; i < ((PEAK_CELLS_X * 2 + 8) % 16) / 2 - 2; i++)
    {
        uint32_t w = *s++;
        *d++ = ((w >> 8) & 0xFF) | ((w >> 16) & 0xFF00);
    }
}

static inline int peak_pixel(const uint8_t * up, const uint8_t * row, const uint8_t * down, int filter)
{
    int l = row[-1], r = row[1], u = up[0], d = down[0];
    int e = row[0] * 4 - l - r - u - d;
    if (e < 0) e = -e;
    if (filter)
    {
        /* less for plain strong edges, as in calc_peak */
        int dx = r - l, dy = d - u;
        if (dx < 0) dx = -dx;
        if (dy < 0) dy = -dy;
        if (dy > dx) dx = dy;
        e = (e - ((dx << filter) >> 2)) * 2;
    }
    return e;
}

/* src: first pixel of the first cell. Returns the threshold, in the units of the cells. */
static int __attribute__((optimize("-O3"))) peak_find(struct peak_map * m, const uint8_t * src, int pitch, int rows, int filter, int per_mille)
{
    for (int i = 0; i <= PEAK_MAX; i++) m->histogram[i] = 0;
    for (int i = 0; i < PEAK_STRIDE; i++) m->cells[0][i] = m->cells[rows + 1][i] = 0;

    peak_read_row(src - pitch, m->luma[3]);
    peak_read_row(src, m->luma[0]);
    for (int y = 0; y < rows; y++)
    {
        int n = (y & 1) * 2;            /* two new rows for each row of cells */
        const uint8_t * r0 = m->luma[(n + 3) & 3] + 2;
        const uint8_t * r1 = m->luma[n] + 2;
        const uint8_t * r2 = m->luma[n + 1] + 2;
        const uint8_t * r3 = m->luma[(n + 2) & 3] + 2;
        peak_read_row(src + (y * 2 + 1) * pitch, m->luma[n + 1]);
        peak_read_row(src + (y * 2 + 2) * pitch, m->luma[(n + 2) & 3]);
        uint8_t * out = m->cells[y + 1];
        out[0] = out[1] = out[2] = out[3] = 0;
        out += 4;
        for (int x = 0; x < PEAK_CELLS_X; x++)
        {
            int a = peak_pixel(r0 + x * 2, r1 + x * 2, r2 + x * 2, filter);
            int b = peak_pixel(r1 + x * 2 + 1, r2 + x * 2 + 1, r3 + x * 2 + 1, filter);
            if (b > a) a = b;
            if (a < 0) a = 0;
            a >>= 1;
            if (a > PEAK_MAX) a = PEAK_MAX;
            out[x] = a;
            m->histogram[a]++;
        }
        out[PEAK_CELLS_X] = out[PEAK_CELLS_X + 1] = out[PEAK_CELLS_X + 2] = out[PEAK_CELLS_X + 3] = 0;
    }

    int left = rows * PEAK_CELLS_X * per_mille / 1000;
    int thr = PEAK_MAX;
    while (thr > PEAK_MIN_THR && (left -= m->histogram[thr]) > 0) thr--;
    return thr;
}

/* is one of the 8 cells around it almost as sharp? */
static inline int peak_has_neighbour(const uint8_t * c, int thr)
{
    int t = thr - thr / 4;
    return c[-1] >= t || c[1] >= t
        || c[-PEAK_STRIDE] >= t || c[-PEAK_STRIDE - 1] >= t || c[-PEAK_STRIDE + 1] >= t
        || c[PEAK_STRIDE] >= t || c[PEAK_STRIDE - 1] >= t || c[PEAK_STRIDE + 1] >= t;
}

#endif
