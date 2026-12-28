/* 200D: sound for RAW video, from the same ring as MJPEG video (crop200d/sound.h).
 * The file gets standard blocks: WAVI at the start, then AUDF, about one per second, all of the same size
 * (mlv_dump needs that). The sound starts exactly with the first frame and has the same timestamp.
 * Called by the recording task only, apart from raw_sound_frame. */
#include "../../crop200d/sound.h"

static CONFIG_INT("raw.sound", raw_sound, 1);
static int raw_sound_blocks;                /* in the current file */
static int raw_sound_begun;
static volatile int raw_sound_frames;
static volatile uint64_t raw_sound_first, raw_sound_last;   /* timestamps of the first and the last frame */

/* the ring holds 4 seconds, so no pre-recording; no pauses; and Canon needs the sound for H.264 */
static int raw_sound_possible(void)
{
    return cam_200d && !pre_record && !rec_trigger && !card_spanning && !use_h264_proxy();
}

static void raw_sound_start(void)
{
    snd_taken = raw_sound_blocks = raw_sound_begun = raw_sound_frames = 0;
    if (raw_sound && raw_sound_possible() && !snd_start()) NotifyBox(3000, "NO SOUND");
}

/* from vsync, for every frame that goes to the file */
static void raw_sound_frame(uint64_t timestamp)
{
    if (!raw_sound_frames) raw_sound_first = timestamp;
    raw_sound_last = timestamp;
    raw_sound_frames++;
}

static void raw_sound_fill_wavi(mlv_wavi_hdr_t *hdr)
{
    memset(hdr, 0, sizeof(*hdr));
    mlv_set_type((mlv_hdr_t *) hdr, "WAVI");
    mlv_set_timestamp((mlv_hdr_t *) hdr, mlv_start_timestamp);
    hdr->blockSize = sizeof(*hdr);
    hdr->format = 1;
    hdr->channels = 2;
    hdr->samplingRate = SND_RATE;
    hdr->bytesPerSecond = SND_RATE * SND_BYTES;
    hdr->blockAlign = SND_BYTES;
    hdr->bitsPerSample = 16;
}

static int write_frames(FILE **pf, void *ptr, int group_size, int num_frames, int card_index);

static uint32_t raw_sound_frame_us(void)
{
    int fps = fps_get_current_x1000();
    return fps > 0 ? 1000000000 / fps : 0;
}

/* Writes the full pieces that are there; with "end" (bytes of the whole clip) everything up to it.
 * Returns 0 if the file can't be written. */
static int raw_sound_write(FILE **pf, uint32_t end)
{
    if (!snd_on || !raw_sound_frames) return 1;
    if (!raw_sound_begun)
    {
        /* the picture was taken about one frame before it was finished */
        snd_begin((uint32_t) (mlv_start_timestamp + raw_sound_first) - raw_sound_frame_us());
        raw_sound_begun = 1;
    }
    uint32_t bytes;
    while ((bytes = snd_next(end, end != 0)))
    {
        mlv_audf_hdr_t *hdr = (mlv_audf_hdr_t *) (snd_buffer - SND_HEAD);
        uint32_t number = snd_taken / SND_CHUNK;
        memset(hdr, 0, SND_HEAD);
        memset(snd_buffer + bytes, 0, SND_CHUNK - bytes);       /* silence after the end */
        mlv_set_type((mlv_hdr_t *) hdr, "AUDF");
        hdr->blockSize = SND_HEAD + SND_CHUNK;
        hdr->timestamp = raw_sound_first + (uint64_t) number * (SND_CHUNK / 192 * 1000);
        hdr->frameNumber = number;
        hdr->frameSpace = SND_HEAD - sizeof(*hdr);
        if (!write_frames(pf, hdr, SND_HEAD + SND_CHUNK, 0, 0)) return 0;
        snd_taken += bytes;
        raw_sound_blocks++;
    }
    return 1;
}

/* When no more frames are captured. Does nothing the second time. */
static void raw_sound_finish(FILE **pf)
{
    if (!snd_started) return;
    if (raw_sound_frames)
    {
        uint32_t us = (uint32_t) (raw_sound_last - raw_sound_first) + raw_sound_frame_us();
        uint32_t end = us / 125 * 24;                           /* 192 bytes per ms */
        raw_sound_write(pf, 0);
        for (int i = 0; i < 10 && snd_on && snd_total < snd_from + end + SND_MARGIN; i++) { msleep(10); snd_look(); }
        raw_sound_write(pf, end);
        snd_stop();
        if (!snd_taken) NotifyBox(3000, "NO SOUND");
    }
    snd_stop();
}
