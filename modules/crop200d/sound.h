/* Sound for MJPEG and RAW video (raw_video/mlv_lite/raw_sound.h). The 200D has a sound processor ("Aproc") that writes what the microphone hears to a ring in
 * memory: 48 kHz, stereo, 16 bit, 4 seconds. It is started and stopped with the same calls as for Canon's own movies
 * (e00e1170, e00e11ca). The buffer functions that ML uses on older cameras do nothing here. See doc/200D.md.
 * All of this is called by the recording task only; Canon's functions wait for another task. */
#define SND_REGS        0xd8000000      /* bit 3: running; +0xa4: where it writes now */
#define SND_RATE        48000
#define SND_BYTES       4               /* one sample, both channels */
#define SND_CHUNK       (48 * 4096)     /* bytes in one piece of the file, about a second */
#define SND_CHUNKS      600             /* MJPEG only */
#define SND_HEAD        512             /* room before the sound for the header of a RAW video block */
#define SND_MARGIN      8192            /* the newest bytes may not be in memory yet */

static int snd_on = 0;                  /* our clip has sound; 0: stopped or never came */
static int snd_started = 0;             /* Canon's sound recording was started by us */
static uint32_t snd_ring, snd_size;
static uint32_t snd_last;               /* place in the ring at the last look */
static uint32_t snd_last_us;
static uint32_t snd_total;              /* bytes since the start, up to snd_last */
static uint32_t snd_from;               /* first byte that belongs to the clip */
static uint32_t snd_taken;              /* bytes of the clip that are in the file */
static uint8_t *snd_buffer;
static int snd_chunks;
static uint32_t snd_offsets[SND_CHUNKS];

/* 0x13: Canon's movies; 1: prepare; 0: stop */
static void snd_canon(int what)
{
    ((void (*)(int, int, int, int)) 0xe0530a07)(what, 0, 0, 0);
}

/* 0: not running */
static uint32_t snd_place(void)
{
    if (!(MEM(SND_REGS) & 8)) return 0;
    uint32_t place = MEM(SND_REGS + 0xa4);
    return place >= snd_ring && place < snd_ring + snd_size ? place & ~3 : 0;
}

/* how much is there by now */
static void snd_look(void)
{
    if (!snd_on) return;
    uint32_t old = cli();
    uint32_t place = snd_place(), now = get_us_clock();
    sei(old);
    if (!place) { snd_on = 0; return; }
    uint32_t bytes = (place - snd_last + snd_size) % snd_size;
    /* the clock tells if whole rounds were missed */
    uint32_t expected = (now - snd_last_us) / 125 * 24;         /* 192 bytes per ms */
    while (expected > bytes + snd_size / 2) bytes += snd_size;
    snd_total += bytes;
    snd_last = place;
    snd_last_us = now;
}

/* returns 1 if sound is coming */
static int snd_start(void)
{
    int (*is_state)(int, int) = (void *) 0xe05515b3;            /* 1: play device on, 2: rec. device on, 0x10: playing, 0x20: recording */
    void (*get_ring)(uint32_t *, uint32_t *, int) = (void *) 0xe04548f7;
    snd_on = snd_started = snd_chunks = 0;
    snd_total = snd_taken = snd_from = 0;
    if (is_state(0x31, 1)) return 0;       /* Canon is using it */
    /* Not from the memory for pictures: RAW video uses all of that. Only kept during the clip */
    uint8_t *memory = __mem_malloc(SND_HEAD + SND_CHUNK, MEM_DMA, __FILE__, __LINE__);
    if (!memory) return 0;
    snd_buffer = memory + SND_HEAD;
    snd_canon(1);
    /* starting it while the device is set up for playing would be an assert */
    if (is_state(0x02, 1))
    {
        snd_canon(0x13);
        snd_started = 1;
        get_ring(&snd_ring, &snd_size, 0);
        int ok = snd_ring >= 0x40001000 && snd_ring < 0x60000000 && snd_size >= SND_RATE * SND_BYTES && snd_size <= 0x200000 && !(snd_size & 3);
        for (int i = 0; ok && i < 20 && !snd_place(); i++) msleep(10);
        snd_last = ok ? snd_place() : 0;
        snd_last_us = get_us_clock();
        snd_on = snd_last != 0;
    }
    return snd_on;
}

static void snd_stop(void)
{
    if (snd_started) snd_canon(0);
    snd_started = snd_on = 0;
    if (snd_buffer) free(snd_buffer - SND_HEAD);
    snd_buffer = 0;
}

/* The clip starts at this time (us). Everything before it is not used. */
static void snd_begin(uint32_t us)
{
    snd_look();
    int32_t before = (int32_t) (snd_last_us - us) / 125 * 24;
    snd_from = before > 0 && (uint32_t) before < snd_total ? (snd_total - before) & ~3 : 0;
}

/* one piece from the ring; what is no longer there becomes silence */
static void snd_copy(uint32_t from, uint32_t bytes)
{
    snd_look();
    /* place of the byte "from": the newest one is at snd_last */
    uint32_t age = snd_total - from;
    if (age > snd_size - SND_MARGIN) { memset(snd_buffer, 0, bytes); return; }
    uint32_t at = (snd_last - snd_ring + snd_size - age) % snd_size;
    uint32_t first = MIN(bytes, snd_size - at);
    memcpy(snd_buffer, (void *) (snd_ring + at), first);
    if (first < bytes) memcpy(snd_buffer + first, (void *) snd_ring, bytes - first);
}

/* Copies the next piece to snd_buffer if there is a full one. end: bytes of the whole clip, 0: not known yet.
 * last: take what is there. The piece that reaches the end may be shorter. Returns its bytes */
static uint32_t snd_next(uint32_t end, int last)
{
    snd_look();
    if (!snd_on || snd_taken % SND_CHUNK) return 0;     /* only the last piece is shorter */
    uint32_t there = snd_total > snd_from + SND_MARGIN ? snd_total - snd_from - SND_MARGIN : 0;
    if (end) there = MIN(there, end);
    uint32_t bytes = there > snd_taken ? MIN(there - snd_taken, SND_CHUNK) & ~3 : 0;
    if (end && snd_taken + bytes == end) last = 1;
    if (!bytes || (bytes < SND_CHUNK && !last)) return 0;
    snd_copy(snd_from + snd_taken, bytes);
    return bytes;
}

/* The same, written to an MJPEG video. Returns the bytes in the file, -1: error */
static int snd_write_some(FILE *f, uint32_t position, uint32_t end, int last)
{
    uint32_t bytes = snd_chunks < SND_CHUNKS ? snd_next(end, last) : 0;
    if (!bytes) return 0;
    uint32_t size = (bytes + 0xfff) & ~0xfff;
    memset(snd_buffer + bytes, 0, size - bytes);
    if (FIO_WriteFile(f, snd_buffer, size) != (int) size) return -1;
    snd_offsets[snd_chunks++] = position;
    snd_taken += bytes;
    return size;
}
