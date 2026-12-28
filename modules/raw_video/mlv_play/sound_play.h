/* Sound of the clips on the 200D (1.0.1), with Canon's own WAV player (AUDMusic, the music of the slideshow).
 *
 * That player reads its file through functions that can be registered for a drive letter. So it gets a WAV file that
 * does not exist: the header is made up, and the samples come from the clip, through a file handle of our own. After
 * the end of the clip's sound there is silence. Canon's functions can wait for each other: they are called from a task
 * of their own, and if they do not come back the clip goes on without sound. */
#define SND_COMMAND     ((int (*)(void *, int)) 0xe028014f)     /* 0 end, 1 init, 3 play, 5 stop */
#define SND_STATUS      ((int (*)(void)) 0xe032203f)            /* 0: nothing is playing */
#define SND_VOLUME      ((void (*)(int)) 0xe0546de3)            /* 0..10 */
#define SND_DEVICE      ((int (*)(int, int)) 0xe05515b3)        /* 1: the device is in one of these states */
#define SND_USERS       MEM(0x780c)                             /* level meter, movie recording */
#define SND_BUFFERS     MEM(0x7824)                             /* +8 size, +12 address for the music */
#define SND_STATE       MEM(0x10a68)                            /* 0 idle, 5 never used, 2 playing */
#define SND_PLAYED      MEM(0x10ab8)                            /* bytes */
#define SND_LETTER      (*(volatile char *) 0x10a60)
#define SND_FUNCTIONS   ((volatile uint32_t *) 0xa64d8)         /* open, close, read, seek, tell, write */

static int  aud_ready = 0;
static uint32_t aud_sample_rate = 0, aud_channels = 0, aud_bytes_per_sec = 0, aud_block_align = 4;

/* files of the clip, and the block index of an MLV (borrowed from mlv_play_mlv while open) */
static FILE **aud_chunks = NULL;
static uint32_t aud_chunk_count = 0;
static mlv_xref_t *aud_xrefs = NULL;
static uint32_t aud_xref_count = 0, aud_xref_idx = 0;
static int64_t  aud_blk_pcm_pos = 0;
static uint32_t aud_blk_pcm_rem = 0, aud_blk_file_num = 0;
/* MJPEG MOV audio: chunk table of the moov (mjpeg_mov.h); NULL for MLV */
static const uint8_t *aud_mov_stsc = NULL, *aud_mov_stco = NULL;
static int aud_mov_co64 = 0;
static uint32_t aud_mov_runs = 0, aud_mov_chunks = 0, aud_mov_chunk = 0, aud_mov_run = 0;

#define AUD_BUF_SIZE 32768
static uint8_t *aud_buf = NULL;
static volatile int aud_eof = 0, aud_playing = 0;

static struct semaphore *snd_go = NULL;
static volatile int snd_busy = 0, snd_start_wanted = 0;
static int snd_header_read = 0;

/* 1..5: Canon's 2..10; 6 and 7 are as loud as it gets, and the samples are made louder */
static int aud_hw_volume(int vol)
{
    return MIN(vol, 5) * 2;
}

static void aud_set_volume(int vol)
{
    if (aud_playing && !snd_busy && vol > 0) SND_VOLUME(aud_hw_volume(vol));
}

static void aud_apply_pcm_boost(int16_t *s, uint32_t count)
{
    if (mlv_play_audio < 6) return;
    int mul = mlv_play_audio >= 7 ? 4 : 2;
    for (uint32_t i = 0; i < count; i++) s[i] = COERCE(s[i] * mul, -32768, 32767);
}

/* Advance to the next block with sound; returns 1 if there is one. */
static int aud_next_block(void)
{
    if (aud_mov_stco)
    {
        /* MOV: chunk i has the samples of the last stsc run whose first chunk (1-based) is <= i + 1 */
        while (aud_mov_chunk < aud_mov_chunks)
        {
            uint32_t c = aud_mov_chunk++;
            while (aud_mov_run + 1 < aud_mov_runs && c + 1 >= mov_be32(aud_mov_stsc + 12 * (aud_mov_run + 1)))
            {
                aud_mov_run++;
            }
            uint32_t samples = mov_be32(aud_mov_stsc + 12 * aud_mov_run + 4);
            if (!samples) continue;
            aud_blk_file_num = 0;
            aud_blk_pcm_pos = aud_mov_co64 ?
                (int64_t)(((uint64_t)mov_be32(aud_mov_stco + 8 * c) << 32) | mov_be32(aud_mov_stco + 8 * c + 4)) :
                (int64_t)mov_be32(aud_mov_stco + 4 * c);
            aud_blk_pcm_rem = samples * aud_block_align;
            return 1;
        }
        aud_eof = 1;
        return 0;
    }
    while (aud_xref_idx < aud_xref_count)
    {
        uint32_t i = aud_xref_idx++;
        if (aud_xrefs[i].frameType != MLV_FRAME_AUDF || aud_xrefs[i].fileNumber >= aud_chunk_count) continue;

        FILE *f = aud_chunks[aud_xrefs[i].fileNumber];
        mlv_audf_hdr_t ah;
        FIO_SeekSkipFile(f, aud_xrefs[i].frameOffset, SEEK_SET);
        if (FIO_ReadFile(f, aud_buf, sizeof(ah)) != sizeof(ah)) continue;
        memcpy(&ah, aud_buf, sizeof(ah));

        uint32_t hdr_total = (uint32_t)sizeof(ah) + ah.frameSpace;
        if (memcmp(ah.blockType, "AUDF", 4) || ah.blockSize <= hdr_total) continue;

        aud_blk_file_num = aud_xrefs[i].fileNumber;
        aud_blk_pcm_pos = aud_xrefs[i].frameOffset + hdr_total;
        aud_blk_pcm_rem = ah.blockSize - hdr_total;
        return 1;
    }
    aud_eof = 1;
    return 0;
}

/* ---- the WAV file (called by Canon's tasks, which have a small stack) ---- */
static int snd_open(const char *name, int flags, int mode)
{
    snd_header_read = 0;
    return 1;
}

static int snd_close(int file) { return 0; }

static int snd_read(int file, uint8_t *out, int size)
{
    int done = 0;
    if (!snd_header_read)
    {
        const uint32_t h[11] = { 0x46464952, 0x40000024, 0x45564157, 0x20746d66,     /* RIFF, size, WAVE, fmt */
            16, 1 | aud_channels << 16, aud_sample_rate, aud_bytes_per_sec, aud_block_align | 16 << 16,
            0x61746164, 0x40000000 };                           /* data, longer than any clip */
        snd_header_read = 1;
        done = MIN(size, (int) sizeof(h));
        memcpy(out, &h, done);
    }
    while (done < size && !aud_eof)
    {
        if (!aud_blk_pcm_rem && !aud_next_block()) break;
        int n = MIN(MIN((uint32_t)(size - done), aud_blk_pcm_rem), (uint32_t) AUD_BUF_SIZE);
        FILE *f = aud_chunks[aud_blk_file_num];
        FIO_SeekSkipFile(f, aud_blk_pcm_pos, SEEK_SET);
        if (FIO_ReadFile(f, aud_buf, n) != n)
        {
            aud_eof = 1;
            break;
        }
        aud_apply_pcm_boost((int16_t *) aud_buf, n / 2);
        memcpy(out + done, aud_buf, n);
        aud_blk_pcm_pos += n;
        aud_blk_pcm_rem -= n;
        done += n;
    }
    memset(out + done, 0, size - done);
    return size;                        /* less would be an error for Canon */
}

static int64_t snd_seek(int file, int unused, uint32_t offset, uint32_t high, int whence) { return offset; }
static int snd_tell(int file) { return 0; }

/* ---- Canon's player (snd_task) ---- */
static int snd_start(void)
{
    static struct { int repeat; const char *path; int zero, gap; void *done; int size; void *buffer; int output, volume; void *user; } play;

    /* Canon asserts all of this. The level meter of LiveView may need a moment to give the device back. */
    for (int i = 0; i < 20 && (SND_USERS || SND_DEVICE(0x33, 1)); i++) msleep(50);
    if (lv || SND_USERS || SND_DEVICE(0x33, 1) || (SND_STATE != 0 && SND_STATE != 5) || SND_LETTER)
        return 0;
    SND_COMMAND(0, 1);
    uint32_t buffers = SND_BUFFERS;
    if (!SND_DEVICE(1, 1) || !buffers || !MEM(buffers + 8) || !MEM(buffers + 12))
    {
        SND_COMMAND(0, 0);
        return 0;
    }

    SND_FUNCTIONS[0] = (uint32_t) snd_open;
    SND_FUNCTIONS[1] = (uint32_t) snd_close;
    SND_FUNCTIONS[2] = (uint32_t) snd_read;
    SND_FUNCTIONS[3] = (uint32_t) snd_seek;
    SND_FUNCTIONS[4] = (uint32_t) snd_tell;
    SND_FUNCTIONS[5] = (uint32_t) snd_tell;
    SND_LETTER = 'S';
    memset(&play, 0, sizeof(play));
    play.path = "S:/CLIP.WAV";
    play.volume = aud_hw_volume(mlv_play_audio);
    int error = SND_COMMAND(&play, 3);
    if (error)                          /* Canon has ended it already */
    {
        SND_LETTER = 0;
        return 0;
    }
    return 1;
}

static void snd_stop(void)
{
    if (SND_STATUS()) SND_COMMAND(0, 5);
    /* it closes the file a little later */
    for (int i = 0; i < 50 && SND_STATE != 0 && SND_STATE != 5; i++) msleep(20);
    SND_COMMAND(0, 0);
    SND_LETTER = 0;
}

static void snd_task(void *unused)
{
    while (1)
    {
        take_semaphore(snd_go, 0);
        if (snd_start_wanted) aud_playing = snd_start();
        else
        {
            snd_stop();
            aud_playing = 0;
        }
        snd_busy = 0;
    }
}

static int snd_wait(void)
{
    for (int i = 0; i < 300 && snd_busy; i++) msleep(10);
    return !snd_busy;
}

static int snd_run(int start)
{
    if (!snd_wait()) return 0;
    snd_start_wanted = start;
    snd_busy = 1;
    give_semaphore(snd_go);
    return snd_wait();
}

/* ---- for the player (mlv_play_task) ---- */
static void aud_stop(void)
{
    if (aud_playing || snd_busy) snd_run(0);
}

static void aud_close(void)
{
    aud_stop();
    aud_ready = 0;
    if (snd_busy || aud_playing) return;        /* Canon did not come back, and may still read */
    if (aud_chunks)
    {
        mlv_play_close_chunks(aud_chunks, aud_chunk_count);
        free(aud_chunks);
    }
    if (aud_buf) fio_free(aud_buf);
    aud_buf = NULL;
    aud_chunks = NULL;
    aud_chunk_count = 0;
    aud_xrefs = NULL;
    aud_mov_stco = aud_mov_stsc = NULL;
}

/* the clip has sound: get what is needed to play it */
static void aud_open(uint32_t rate, uint32_t channels)
{
    if (rate != 48000 && rate != 44100) return;
    if (!snd_go)
    {
        snd_go = create_named_semaphore("mlv_play_sound", SEM_CREATE_LOCKED);
        if (!snd_go) return;
        task_create("mlv_play_sound", 0x1c, 0x2000, snd_task, 0);
    }
    aud_buf = fio_malloc(AUD_BUF_SIZE);
    if (!aud_buf) return;
    /* the video's own files are at another place all the time */
    aud_chunks = mlv_play_load_chunks(mlv_play_current_filename, &aud_chunk_count);
    if (!aud_chunks) return;
    aud_sample_rate = rate;
    aud_channels = channels;
    aud_block_align = channels * 2;
    aud_bytes_per_sec = rate * aud_block_align;
    aud_ready = 1;
}

/* Scan xrefs once before playback to find WAVI (regardless of timestamp sort order) and AUDF. */
static void aud_init_clip(FILE **chunk_files, uint32_t chunk_count, mlv_xref_t *xrefs, uint32_t entry_count)
{
    aud_close();
    if (snd_busy || aud_playing) return;

    int has_audf = 0;
    mlv_wavi_hdr_t wavi;
    memset(&wavi, 0, sizeof(wavi));

    for (uint32_t i = 0; i < entry_count && !has_audf; i++) has_audf = xrefs[i].frameType == MLV_FRAME_AUDF;
    for (uint32_t i = 0; i < entry_count && has_audf && !wavi.samplingRate; i++)
    {
        if (xrefs[i].frameType != MLV_FRAME_UNSPECIFIED || xrefs[i].fileNumber >= chunk_count) continue;
        FILE *f = chunk_files[xrefs[i].fileNumber];
        FIO_SeekSkipFile(f, xrefs[i].frameOffset, SEEK_SET);
        if (mlv_play_read_small(f, &wavi, sizeof(wavi)) != sizeof(wavi) || memcmp(wavi.blockType, "WAVI", 4))
        {
            memset(&wavi, 0, sizeof(wavi));
        }
    }

    if (wavi.samplingRate && wavi.bitsPerSample == 16 && wavi.channels >= 1 && wavi.channels <= 2)
    {
        aud_xrefs = xrefs;
        aud_xref_count = entry_count;
        aud_open(wavi.samplingRate, wavi.channels);
    }
}

/* returns when it can be heard, and the clock of the video starts from there */
static void aud_start_at_frame(uint32_t frame_idx, uint32_t fps_nom, uint32_t fps_den)
{
    if (!aud_ready || mlv_play_audio <= 0 || aud_playing || snd_busy) return;
    if (!fps_nom) { fps_nom = 24000; fps_den = 1001; }
    uint64_t skip = ((uint64_t)frame_idx * fps_den * aud_bytes_per_sec) / fps_nom;
    skip = (skip / aud_block_align) * aud_block_align;

    aud_xref_idx = 0;
    aud_mov_chunk = 0;
    aud_mov_run = 0;
    aud_blk_pcm_rem = 0;
    aud_eof = 0;

    /* Seek to byte offset across the blocks */
    while (skip > 0 && aud_next_block())
    {
        uint32_t n = MIN(skip, (uint64_t) aud_blk_pcm_rem);
        aud_blk_pcm_pos += n;
        aud_blk_pcm_rem -= n;
        skip -= n;
    }

    if (!snd_run(1) || !aud_playing)
    {
        aud_ready = 0;                  /* not again for every frame */
    }
    else
    {
        for (int i = 0; i < 100 && !SND_PLAYED; i++) msleep(10);
    }
    mlv_play_flush_queue(mlv_play_queue_fps);
}
