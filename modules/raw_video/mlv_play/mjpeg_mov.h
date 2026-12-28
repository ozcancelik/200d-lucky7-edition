/* ---- MJPEG MOV playback (files written by crop200d) ----
 * Index: moov box (at the end of the file): video stsz + stco/co64.
 * Video: baseline JPEG, decoded by Canon's hardware and scaled to the LCD. */

typedef struct
{
    uint8_t *mem;               /* moov box (fio_malloc) */
    const uint8_t *moov;        /* cacheable view of mem */
    uint32_t moov_size;
    const uint8_t *stsz, *stco; /* video tables (start of entries) */
    int co64;
    uint32_t count, const_size, max_size;
    uint32_t w, h, sar_n, sar_d;
    uint32_t fps_nom, fps_den;
    const uint8_t *a_stsc, *a_stco;
    int a_co64;
    uint32_t a_runs, a_chunks;
    uint32_t a_rate, a_ch, a_bits;
} mov_index_t;

static uint32_t mov_be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static uint32_t mov_be16(const uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }

/* our files are named Jdd-hhmm.MOV, or K, L ... if there is one already */
static int mov_name_ok(const char *name)
{
    int n = strlen(name);
    const char *s = strrchr(name, '/');
    if (s) { name = s + 1; n = strlen(name); }
    return n == 12 && name[0] >= 'J' && name[0] <= 'Z' && name[3] == '-' && name[8] == '.' &&
           (streq(name + 9, "MOV") || streq(name + 9, "mov"));
}

static int mov_is_mov_path(const char *path)
{
    int n = strlen(path);
    return n > 4 && (streq(path + n - 3, "MOV") || streq(path + n - 3, "mov"));
}

/* the D-cache may hold stale lines of a buffer that was just filled by DMA: drop them (by address,
 * so cache-locked patch lines elsewhere are not touched) */
static void mov_dcache_inval(const void *p, uint32_t n)
{
    dcache_clean_inval((uint32_t) CACHEABLE(p) & ~31, n + 32);
}

/* child box of type t inside [p, e); returns the box start or NULL */
static const uint8_t *mov_child(const uint8_t *p, const uint8_t *e, const char *t)
{
    while (p && p + 8 <= e)
    {
        uint32_t s = mov_be32(p);
        if (s < 8 || p + s > e) return NULL;
        if (!memcmp(p + 4, t, 4)) return p;
        p += s;
    }
    return NULL;
}
#define MOV_END(b) ((b) + mov_be32(b))

static void mov_free_index(mov_index_t *m)
{
    if (m->mem) fio_free(m->mem);
    memset(m, 0, sizeof(*m));
}

static void mov_snap_fps(mov_index_t *m, uint64_t fps1000)
{
    static const uint32_t ntsc[] = { 23976, 29970, 47952, 59940 };
    for (int i = 0; i < 4; i++)
    {
        if (fps1000 + 30 >= ntsc[i] && fps1000 <= ntsc[i] + 30)
        {
            m->fps_nom = ((ntsc[i] + 500) / 1000) * 1000;   /* 23976 -> 24000/1001 */
            m->fps_den = 1001;
            return;
        }
    }
    uint32_t r = (uint32_t)((fps1000 + 500) / 1000);
    if (r >= 1 && (uint64_t)r * 1000 + 30 >= fps1000 && fps1000 + 30 >= (uint64_t)r * 1000)
    {
        m->fps_nom = r; m->fps_den = 1;
        return;
    }
    m->fps_nom = (uint32_t)fps1000;
    m->fps_den = 1000;
}

/* Parse the video and audio tracks of a loaded moov. Returns 1 if a JPEG video track was found. */
static int mov_parse_moov(mov_index_t *m)
{
    const uint8_t *mv = m->moov, *me = mv + m->moov_size;
    const uint8_t *trak = mov_child(mv + 8, me, "trak");
    int have_video = 0;

    while (trak)
    {
        const uint8_t *te = MOV_END(trak);
        const uint8_t *mdia = mov_child(trak + 8, te, "mdia");
        const uint8_t *hdlr = mdia ? mov_child(mdia + 8, MOV_END(mdia), "hdlr") : NULL;
        const uint8_t *mdhd = mdia ? mov_child(mdia + 8, MOV_END(mdia), "mdhd") : NULL;
        const uint8_t *minf = mdia ? mov_child(mdia + 8, MOV_END(mdia), "minf") : NULL;
        const uint8_t *stbl = minf ? mov_child(minf + 8, MOV_END(minf), "stbl") : NULL;
        if (hdlr && mdhd && stbl && mov_be32(hdlr) >= 20 && mov_be32(mdhd) >= 32)
        {
            const uint8_t *se = MOV_END(stbl);
            const uint8_t *stsd = mov_child(stbl + 8, se, "stsd");
            const uint8_t *entry = (stsd && mov_be32(stsd) >= 16 + 36) ? stsd + 16 : NULL;
            const uint8_t *co = mov_child(stbl + 8, se, "stco");
            int is64 = 0;
            if (!co) { co = mov_child(stbl + 8, se, "co64"); is64 = 1; }
            uint32_t timescale, duration;
            if (mdhd[8] == 1) { timescale = mov_be32(mdhd + 28); duration = mov_be32(mdhd + 36); }
            else              { timescale = mov_be32(mdhd + 20); duration = mov_be32(mdhd + 24); }

            if (!memcmp(hdlr + 16, "vide", 4) && !have_video && entry && co && !memcmp(entry + 4, "jpeg", 4))
            {
                const uint8_t *stsz = mov_child(stbl + 8, se, "stsz");
                if (stsz && mov_be32(stsz) >= 20)
                {
                    m->const_size = mov_be32(stsz + 12);
                    m->count = mov_be32(stsz + 16);
                    m->stsz = stsz + 20;
                    m->stco = co + 16;
                    m->co64 = is64;
                    uint32_t ncho = mov_be32(co + 12);
                    if (ncho < m->count ||
                        (!m->const_size && m->stsz + 4 * m->count > MOV_END(stsz)) ||
                        m->stco + (is64 ? 8 : 4) * m->count > MOV_END(co) || !m->count)
                    {
                        return 0;
                    }
                    m->w = mov_be16(entry + 32);
                    m->h = mov_be16(entry + 34);
                    m->sar_n = m->sar_d = 1;
                    const uint8_t *ee = entry + mov_be32(entry);
                    const uint8_t *pasp = (ee > entry + 86 && ee <= MOV_END(stsd)) ? mov_child(entry + 86, ee, "pasp") : NULL;
                    if (pasp && mov_be32(pasp) >= 16 && mov_be32(pasp + 8) && mov_be32(pasp + 12))
                    {
                        m->sar_n = mov_be32(pasp + 8);
                        m->sar_d = mov_be32(pasp + 12);
                    }
                    m->max_size = m->const_size;
                    for (uint32_t i = 0; !m->const_size && i < m->count; i++)
                    {
                        uint32_t s = mov_be32(m->stsz + 4 * i);
                        if (s > m->max_size) m->max_size = s;
                    }
                    uint64_t fps1000 = (timescale && duration) ? (uint64_t)m->count * 1000 * timescale / duration : 24000;
                    mov_snap_fps(m, fps1000);
                    have_video = 1;
                }
            }
            else if (!memcmp(hdlr + 16, "soun", 4) && entry && co && !memcmp(entry + 4, "sowt", 4))
            {
                const uint8_t *stsc = mov_child(stbl + 8, se, "stsc");
                if (stsc && mov_be32(stsc) >= 16)
                {
                    m->a_runs = mov_be32(stsc + 12);
                    m->a_stsc = stsc + 16;
                    m->a_chunks = mov_be32(co + 12);
                    m->a_stco = co + 16;
                    m->a_co64 = is64;
                    m->a_ch = mov_be16(entry + 24);
                    m->a_bits = mov_be16(entry + 26);
                    m->a_rate = mov_be32(entry + 32) >> 16;
                    if (m->a_stsc + 12 * m->a_runs > MOV_END(stsc) ||
                        m->a_stco + (is64 ? 8 : 4) * m->a_chunks > MOV_END(co) ||
                        !m->a_runs || m->a_bits != 16 || m->a_ch < 1 || m->a_ch > 2 || !m->a_rate)
                    {
                        m->a_chunks = 0;
                    }
                }
            }
        }
        trak = mov_child(te, me, "trak");
    }
    return have_video;
}

/* Find and load the moov box (top-level walk: header, then one mdat per write batch, moov last).
 * Returns 1 on success; on failure m is zeroed. */
static int mov_load_index(FILE *f, mov_index_t *m)
{
    memset(m, 0, sizeof(*m));
    int64_t pos = 0;
    for (int step = 0; step < 200000; step++)
    {
        uint8_t h[16];
        FIO_SeekSkipFile(f, pos, SEEK_SET);
        if (mlv_play_read_small(f, h, 16) < 8) return 0;
        uint64_t size = mov_be32(h);
        uint32_t hl = 8;
        if (size == 1) { size = ((uint64_t)mov_be32(h + 8) << 32) | mov_be32(h + 12); hl = 16; }
        if (size < hl) return 0;
        if (!memcmp(h + 4, "moov", 4))
        {
            if (size > 16 * 1024 * 1024 || hl != 8) return 0;
            m->moov_size = (uint32_t) size;
            m->mem = fio_malloc(m->moov_size + 64);
            if (!m->mem) return 0;
            mov_dcache_inval(m->mem, m->moov_size + 64);
            FIO_SeekSkipFile(f, pos, SEEK_SET);
            int ok = FIO_ReadFile(f, m->mem, m->moov_size) == (int32_t) m->moov_size;
            mov_dcache_inval(m->mem, m->moov_size + 64);
            m->moov = (const uint8_t *) CACHEABLE(m->mem);
            if (ok && mov_parse_moov(m)) return 1;
            mov_free_index(m);
            return 0;
        }
        pos += (int64_t) size;
    }
    return 0;
}

static inline uint32_t mov_frame_size(const mov_index_t *m, uint32_t i)
{
    return m->const_size ? m->const_size : mov_be32(m->stsz + 4 * i);
}

static inline int64_t mov_frame_off(const mov_index_t *m, uint32_t i)
{
    if (m->co64) return (int64_t)(((uint64_t)mov_be32(m->stco + 8 * i) << 32) | mov_be32(m->stco + 8 * i + 4));
    return (int64_t) mov_be32(m->stco + 4 * i);
}

static void mov_fill(uint32_t *out, int pixels, uint32_t v)
{
    for (int i = 0; i < pixels / 2; i++) out[i] = v;
}

/* ---- decoded JPEG -> the YUV picture, fitted (display aspect from SAR) and centred, black around ---- */
__attribute__((optimize("O2")))
static void mov_scale(const uint8_t *yuv, int w, int h, uint32_t sar_n, uint32_t sar_d, uint8_t *dst, int pitch, int W, int H,
                      uint32_t sign)
{
    static uint16_t column[PL_W];
    uint64_t dw = (uint64_t) w * (sar_n ? sar_n : 1), dh = (uint64_t) h * (sar_d ? sar_d : 1);
    if (W > PL_W || !dw || !dh) return;
    int ow = W, oh = (int)((uint64_t) W * dh / dw);
    if (oh > H) { oh = H; ow = (int)((uint64_t) H * dw / dh); }
    ow &= ~1;
    if (ow < 2 || oh < 1) return;
    int ox = ((W - ow) / 2) & ~1, oy = (H - oh) / 2;
    for (int x = 0; x < ow; x++) column[x] = (2 * x + 1) * w / (2 * ow);
    yuv = CACHEABLE(yuv);
    for (int j = 0; j < H; j++)
    {
        uint32_t *o = (uint32_t *)(dst + j * pitch);
        if (j < oy || j >= oy + oh)
        {
            mov_fill(o, W, sign);
            continue;
        }
        if (ox > 0)
        {
            mov_fill(o, ox, sign);
            mov_fill(o + (ox + ow) / 2, W - ox - ow, sign);
        }
        o += ox / 2;
        const uint8_t *line = yuv + (2 * (j - oy) + 1) * h / (2 * oh) * w * 2;
        dcache_clean_inval((uint32_t) line & ~31, w * 2 + 64);
        for (int p = 0; p < ow / 2; p++)
        {
            const uint8_t *c = line + (column[2 * p] & ~1) * 2;
            /* U and V are signed, sign: 0x00800080 to change that */
            o[p] = (c[0] | (uint32_t) line[column[2 * p] * 2 + 1] << 8 | (uint32_t) c[2] << 16
                    | (uint32_t) line[column[2 * p + 1] * 2 + 1] << 24) ^ sign;
        }
    }
}

/* room for whole blocks of 16x16 */
static void *mov_yuv_alloc(const mov_index_t *m)
{
    if (m->w < 64 || m->h < 64 || m->w > 5760 || m->h > 4000) return NULL;
    return fio_malloc(((m->w + 15) & ~15) * ((m->h + 15) & ~15) * 2 + 0x100);
}

static int mov_decode(void *jpeg, uint32_t size, void *yuv, int w, int h)
{
    const uint8_t *j = UNCACHEABLE(jpeg);
    /* Canon's function stops the camera if a picture never ends */
    if (size < 64 || j[0] != 0xff || j[1] != 0xd8 || j[size - 2] != 0xff || j[size - 1] != 0xd9) return 0;
    return pl_decoder_free(1) && dec_jpeg(jpeg, size, PL_ALIGN(yuv), w, h);
}

/* ---- render task side ----
 * The render task has the JPEG decoded by the hardware. Meanwhile another task makes the picture before it smaller and
 * shows it. Without memory for two decoded pictures it is one after the other. */
static void *mov_yuv[2];                /* pl_yuv_sem */
static uint32_t mov_sar_n = 1, mov_sar_d = 1;
static volatile uint32_t mov_bad = 0;
static struct semaphore *mov_go = 0, *mov_idle = 0;
static volatile int mov_run = 0, mov_alive = 0;
static int mov_next = 0;
static struct { void *yuv; int w, h; } mov_show;

static void mov_show_task(void *unused)
{
    while (1)
    {
        take_semaphore(mov_go, 0);
        if (!mov_run) break;
        if (hw.on)
        {
            mov_scale(PL_ALIGN(mov_show.yuv), mov_show.w, mov_show.h, mov_sar_n, mov_sar_d, hw_next(), HW_W * 2, PL_W, PL_H, HW_SIGN);
            hw_flip();
        }
        else
        {
            struct vram_info *vr = get_yuv422_vram();
            mov_scale(PL_ALIGN(mov_show.yuv), mov_show.w, mov_show.h, mov_sar_n, mov_sar_d, vr->vram, vr->pitch, vr->width, vr->height, 0);
            pl_present();
        }
        give_semaphore(mov_idle);
    }
    mov_alive = 0;
}

static void mov_render(frame_buf_t *b)
{
    if (!b->frameData) return;
    take_semaphore(pl_yuv_sem, 0);
    if (mov_yuv[0] && mov_run)
    {
        void *yuv = mov_yuv[mov_next];
        if (!mov_yuv[1])                /* the only one, wait until nobody needs it */
        {
            take_semaphore(mov_idle, 0);
            give_semaphore(mov_idle);
        }
        if (mov_decode(b->frameData, b->dataSize, yuv, b->xRes, b->yRes))
        {
            take_semaphore(mov_idle, 0);
            mov_show.yuv = yuv;
            mov_show.w = b->xRes;
            mov_show.h = b->yRes;
            if (mov_yuv[1]) mov_next ^= 1;
            give_semaphore(mov_go);
        }
        else mov_bad++;
    }
    give_semaphore(pl_yuv_sem);
}

static int mov_start(const mov_index_t *m)
{
    if (mov_alive) return 0;
    if (!mov_go) mov_go = create_named_semaphore("mlv_play_mov_go", SEM_CREATE_LOCKED);
    if (!mov_idle) mov_idle = create_named_semaphore("mlv_play_mov_idle", SEM_CREATE_LOCKED);
    if (!mov_go || !mov_idle) return 0;
    while (take_semaphore(mov_go, 1) == 0);
    while (take_semaphore(mov_idle, 1) == 0);
    give_semaphore(mov_idle);
    take_semaphore(pl_yuv_sem, 0);
    mov_next = 0;
    mov_yuv[0] = mov_yuv_alloc(m);
    mov_yuv[1] = mov_yuv[0] ? mov_yuv_alloc(m) : NULL;
    if (mov_yuv[0])
    {
        pl_present();                   /* what was there before is gone */
        take_semaphore(pl_sem, 0);
        pl_mov = 1;
        give_semaphore(pl_sem);
        mov_run = mov_alive = 1;
        task_create("mlv_play_mov", 0x1d, 0x2000, mov_show_task, 0);
    }
    give_semaphore(pl_yuv_sem);
    return mov_yuv[0] != NULL;
}

static void mov_stop(void)
{
    take_semaphore(pl_yuv_sem, 0);      /* the render task is not decoding now */
    take_semaphore(mov_idle, 2000);     /* and the last picture is on the screen */
    mov_run = 0;
    give_semaphore(mov_go);
    for (int i = 0; i < 100 && mov_alive; i++) msleep(20);
    for (int i = 0; i < 2; i++)
    {
        if (mov_yuv[i] && !mov_alive) fio_free(mov_yuv[i]);
        mov_yuv[i] = NULL;
    }
    pl_mov = 0;
    give_semaphore(pl_yuv_sem);
}

/* ---- audio: chunk table of the MOV (see aud_next_block) ---- */
static void aud_init_mov(const mov_index_t *m)
{
    aud_close();
    if (!m->a_chunks || snd_busy || aud_playing) return;
    aud_mov_stsc = m->a_stsc;
    aud_mov_stco = m->a_stco;
    aud_mov_co64 = m->a_co64;
    aud_mov_runs = m->a_runs;
    aud_mov_chunks = m->a_chunks;
    aud_open(m->a_rate, m->a_ch);
}

/* ---- reader (mlv_play_task) ---- */
static void mlv_play_mov(char *filename, FILE **chunk_files, uint32_t chunk_count)
{
    mov_index_t m;
    FILE *f = chunk_files[0];
    if (!mov_load_index(f, &m))
    {
        bmp_printf(FONT_LARGE, 30, 100, "Cannot play MOV:");
        bmp_printf(FONT_MED, 40, 100 + font_large.height + 1, "%s", filename);
        bmp_printf(FONT_MED, 40, 100 + font_large.height + font_med.height + 2,
                   "no MJPEG index (another kind of clip, or recording cut off)");
        return;
    }

    aud_init_mov(&m);
    mov_sar_n = m.sar_n;
    mov_sar_d = m.sar_d;
    mov_bad = 0;
    if (!mov_start(&m))
    {
        bmp_printf(FONT_MED, 30, 400, "Not enough RAM for %dx%d", m.w, m.h);
        aud_close();
        mov_free_index(&m);
        return;
    }

    msg_queue_post(mlv_play_queue_osd, (uint32_t) 0);

    uint32_t fps_timer_started = 0, i = 0;
    uint32_t alloc_size = m.max_size + 0x1100;
    int dw = (int)((uint64_t) m.w * m.sar_n / m.sar_d);

    while (1)
    {
        /* after playback is finished, return to beginning and put into pause */
        if (i >= m.count)
        {
            i = 0;
            aud_stop();
            mlv_play_flush_queue(mlv_play_queue_fps);
            mlv_play_info = (mlv_play_info == 1 ? 2 : mlv_play_info);
            mlv_play_paused = 1;
        }

        while (mlv_play_paused && !mlv_play_should_stop())
        {
            if (aud_playing) aud_stop();
            if (!mlv_play_osd_alive) mlv_play_inline_osd_poll(30);
            else msleep(50);
        }

        if (mlv_play_should_stop()) break;

        /* realtime: skip frames while behind the clock */
        if (fps_timer_started)
        {
            uint32_t behind = 0;
            msg_queue_count(mlv_play_queue_fps, &behind);
            if (behind > 0)
            {
                uint32_t temp = 0;
                msg_queue_receive(mlv_play_queue_fps, &temp, 50);
                i++;
                continue;
            }
        }

        frame_buf_t *buffer = NULL;
        while (msg_queue_receive(mlv_play_queue_empty, &buffer, 50) && !mlv_play_should_stop())
        {
            if (!mlv_play_osd_alive) mlv_play_inline_osd_poll(1);
        }
        if (mlv_play_should_stop())
        {
            if (buffer) msg_queue_post(mlv_play_queue_empty, (uint32_t) buffer);
            break;
        }

        if (buffer->allocSize < alloc_size || !buffer->frameBuffer)
        {
            if (buffer->frameBuffer) fio_free(buffer->frameBuffer);
            buffer->frameBuffer = fio_malloc(alloc_size);
            buffer->frameSize = 0;
            buffer->allocSize = buffer->frameBuffer ? alloc_size : 0;
            buffer->frameBufferAligned = buffer->frameBuffer ?
                (void *)(((uint32_t) buffer->frameBuffer + 0x1000) & ~0xFFF) : NULL;
        }
        if (!buffer->frameBuffer)
        {
            msg_queue_post(mlv_play_queue_empty, (uint32_t) buffer);
            bmp_printf(FONT_MED, 30, 400, "allocation failed");
            beep();
            msleep(1000);
            break;
        }

        uint32_t sz = mov_frame_size(&m, i);
        int64_t off = mov_frame_off(&m, i);
        if (sz <= m.max_size) FIO_SeekSkipFile(f, off, SEEK_SET);
        if (sz > m.max_size)
        {
            msg_queue_post(mlv_play_queue_empty, (uint32_t) buffer);
            bmp_printf(FONT_MED, 30, 400, "bad frame %d", i);
            break;
        }
        mov_dcache_inval(buffer->frameBufferAligned, sz);
        int32_t r = FIO_ReadFile(f, buffer->frameBufferAligned, sz);
        if (r != (int32_t) sz)
        {
            msg_queue_post(mlv_play_queue_empty, (uint32_t) buffer);
            bmp_printf(FONT_MED, 30, 400, "reading failed");
            beep();
            msleep(1000);
            break;
        }

        buffer->frameData = buffer->frameBufferAligned;
        buffer->dataSize = sz;
        buffer->isMjpeg = 1;
        buffer->isProxy = 0;
        buffer->xRes = m.w;
        buffer->yRes = m.h;
        buffer->frameIndex = i;
        buffer->totalFrames = m.count;

        snprintf(buffer->messages.topLeft, SCREEN_MSG_LEN, "");
        snprintf(buffer->messages.topRight, SCREEN_MSG_LEN, "");
        snprintf(buffer->messages.botLeft, SCREEN_MSG_LEN, "%s: %dx%d MJPEG%s",
                 filename + MAX(0, (int) strlen(filename) - 12), dw, m.h,
                 (aud_ready && mlv_play_audio > 0) ? " A" : "");
        snprintf(buffer->messages.botRight, SCREEN_MSG_LEN, "%s%d/%d",
                 mov_bad ? "ERR " : "", i + 1, m.count);

        if (!fps_timer_started)
        {
            mlv_play_start_fps_timer(m.fps_nom, m.fps_den);
            fps_timer_started = 1;
        }

        if (aud_ready && mlv_play_audio > 0 && !mlv_play_paused)
        {
            if (!aud_playing) aud_start_at_frame(i, m.fps_nom, m.fps_den);
        }
        else if (aud_playing)
        {
            aud_stop();
        }

        /* wait till it is time to show this frame */
        uint32_t temp = 0;
        while (msg_queue_receive(mlv_play_queue_fps, &temp, 50))
        {
            if (!mlv_play_osd_alive) mlv_play_inline_osd_poll(1);
            if (mlv_play_should_stop() || mlv_play_paused) break;
        }

        if (!mlv_play_render_alive)
        {
            static uint32_t inline_hud_loop = 0;
            if (i == 0) inline_hud_loop = 0;
            mlv_play_render_frame(buffer);
            mlv_play_draw_hud(buffer, &inline_hud_loop);
            pl_touch();
            mlv_play_inline_osd_poll(1);
            msg_queue_post(mlv_play_queue_empty, (uint32_t) buffer);
        }
        else
        {
            if (!mlv_play_osd_alive) mlv_play_inline_osd_poll(1);
            while (msg_queue_post(mlv_play_queue_render, (uint32_t) buffer))
            {
                if (mlv_play_should_stop())
                {
                    msg_queue_post(mlv_play_queue_empty, (uint32_t) buffer);
                    break;
                }
                if (!mlv_play_osd_alive) mlv_play_inline_osd_poll(10);
                else msleep(10);
            }
        }
        i++;
    }

    if (fps_timer_started) mlv_play_stop_fps_timer();
    aud_close();
    /* the render task may still be decoding the last frame */
    for (int w = 0; w < 50 && mlv_play_render_alive; w++)
    {
        uint32_t queued = 0;
        msg_queue_count(mlv_play_queue_render, &queued);
        if (!queued) break;
        msleep(20);
    }
    mov_stop();
    mov_free_index(&m);
    (void) chunk_count;
}

/* ---- gallery thumbnail (mlv_play_task) ---- */
static int mov_thm_build(const char *path, uint32_t file_size, mlv_thm_hdr_t *hdr, uint8_t *uyvy_buf, int tw, int th)
{
    FILE *f = FIO_OpenFile(path, O_RDONLY | O_SYNC);
    if (!f) return 0;
    mov_index_t m;
    int ok = 0;
    if (mov_load_index(f, &m))
    {
        memset(hdr, 0, sizeof(*hdr));
        memcpy(hdr->magic, "MTHM", 4);
        hdr->version = 2;
        hdr->mlvSize = file_size;
        hdr->thumbW = tw;
        hdr->thumbH = th;
        hdr->xRes = m.w;
        hdr->yRes = m.h;
        hdr->xBin = (m.sar_n >= m.sar_d) ? (uint8_t)(m.sar_n / m.sar_d) : 1;
        hdr->yBin = (m.sar_d > m.sar_n) ? (uint8_t)(m.sar_d / m.sar_n) : 1;
        hdr->bpp = 8;
        hdr->fps100 = (uint16_t)((uint64_t) m.fps_nom * 100 / m.fps_den);
        hdr->frameCount = m.count;

        uint32_t sz = mov_frame_size(&m, 0);
        int64_t off = mov_frame_off(&m, 0);
        uint8_t *mem = fio_malloc(sz + 128);
        void *yuv = mov_yuv_alloc(&m);
        if (mem && yuv)
        {
            FIO_SeekSkipFile(f, off, SEEK_SET);
            if (FIO_ReadFile(f, PL_ALIGN(mem), sz) == (int32_t) sz && mov_decode(PL_ALIGN(mem), sz, yuv, m.w, m.h))
            {
                mov_scale(PL_ALIGN(yuv), m.w, m.h, m.sar_n, m.sar_d, uyvy_buf, tw * 2, tw, th, 0);
                ok = 1;
            }
        }
        if (yuv) fio_free(yuv);
        if (mem) fio_free(mem);
        mov_free_index(&m);
    }
    FIO_CloseFile(f);
    return ok;
}
