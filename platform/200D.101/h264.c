/* H.264 ALL-I for the 200D 1.0.1: 90 Mbit/s in 1080p, 80 in 720p. Canon's menu only has IPB.
 *
 * Canon's recorder knows ALL-I (bit rate table e00de672, GOP length e00de63c, encoder setup e00de784). The movie
 * property 0x80000039 says which kind; the recorder copies it to its own structure (e009db94) and reads the copy once,
 * when a recording starts (e009cc30). We change only that copy, in RAM: the property and the saved settings stay as
 * they are. Canon writes the copy again whenever the movie mode changes, so it is checked all the time.
 *
 * ALL-I with a size or frame rate that is not in Canon's table is an assert, see allowed(). */
#include <dryos.h>
#include <menu.h>
#include <config.h>
#include <property.h>
#include <propvalues.h>
#include <tasks.h>
#include <bmp.h>
#include <lvinfo.h>

#define MVR_KIND    (0x3c8 / 4)     /* 0: normal movie, 0xe, 0xf0, 0xf1: HDR movie (e043351a) */
#define MVR_SIZE    (0x3cc / 4)     /* 0: 1080p, 1: 720p, 2: 480p */
#define MVR_FPS     (0x3d4 / 4)     /* x100 */
#define MVR_GOP     (0x3dc / 4)     /* 1: ALL-I, 3: IPB, 4: MJPEG */
#define GOP_ALL_I   1
#define GOP_IPB     3

/* What Canon's GUI knows about its own recording, GUI_SetRecordingState (e04a84da).
 * 0: no, 1 and 2: starting, 3: recording, 4: stopping. Only read here. */
#define CANON_REC_STATE MEM(0x6700)
#define REC_ON          3

static CONFIG_INT("h264.all_i", all_i, 0);

static volatile uint32_t * recorder(void)
{
    uint32_t p = (uint32_t) MVR_190_STRUCT;
    return (p & 3) || p < 0x100000 || p > 0x10000000 ? 0 : (volatile uint32_t *) p;
}

static int is_hdr(uint32_t kind)
{
    return kind == 0xe || kind == 0xf0 || kind == 0xf1;
}

/* for mlv_lite: RAW video does not work in Canon's HDR movie mode, it froze the camera once */
int canon_hdr_movie(void)
{
    volatile uint32_t * r = recorder();
    return r && is_hdr(r[MVR_KIND]);
}

/* Mbit/s for ALL-I, 0: Canon has no ALL-I for this mode */
static int allowed(volatile uint32_t * r)
{
    uint32_t kind = r[MVR_KIND];
    uint32_t fps = r[MVR_FPS];
    /* Canon only has IPB for HDR movies, but the encoder looks at size, frame rate and GOP, not at the kind */
    if (is_hdr(kind))
        return r[MVR_SIZE] == 0 && (fps == 2500 || fps == 2997) ? 90 : 0;
    if (kind != 0) return 0;
    if (r[MVR_SIZE] == 0) return fps == 2398 || fps == 2400 || fps == 2500 || fps == 2997 ? 90 : 0;
    if (r[MVR_SIZE] == 1) return fps == 5000 || fps == 5994 ? 80 : 0;
    return 0;
}

static void all_i_step(void)
{
    static int changed = 0;
    volatile uint32_t * r = recorder();
    if (!r || CANON_REC_STATE) return;

    uint32_t old = cli();
    int want = all_i && allowed(r);
    if (want && r[MVR_GOP] == GOP_IPB)
    {
        r[MVR_GOP] = GOP_ALL_I;
        changed = 1;
    }
    else if (!want && changed)
    {
        if (r[MVR_GOP] == GOP_ALL_I) r[MVR_GOP] = GOP_IPB;
        changed = 0;
    }
    sei(old);
}

/* Our overlays hide Canon's red dot, and ML is not told about MP4 recordings (property_whitelist.h), so the top bar
 * gets its own indicator, where RAW video has one too. */
static int rec_seconds = 0;

static void rec_step(void)
{
    static int last_state = 0, start = 0;
    int state = CANON_REC_STATE;
    if (state > 4) state = 0;
    int seconds = rec_seconds;
    if (state != last_state)
    {
        if (state == REC_ON) start = get_ms_clock();
        if (state == REC_ON || state == 0) seconds = 0;
    }
    if (state == REC_ON) seconds = (get_ms_clock() - start) / 1000;
    if (state != last_state || seconds != rec_seconds)
    {
        rec_seconds = seconds;
        last_state = state;
        lens_display_set_dirty();
    }
}

/* for bmp.c */
int canon_movie_recording(void)
{
    uint32_t state = CANON_REC_STATE;
    return state && state <= 4;
}

static LVINFO_UPDATE_FUNC(rec_update)
{
    LVINFO_BUFFER(16);
    uint32_t state = CANON_REC_STATE;
    if (state == 0 || state > 4 || !lv || !is_movie_mode()) return;
    snprintf(buffer, sizeof(buffer), "REC %02d:%02d", rec_seconds / 60, rec_seconds % 60);
    item->color_fg = COLOR_WHITE;
    item->color_bg = state == REC_ON ? COLOR_RED : COLOR_ORANGE;
}

static struct lvinfo_item rec_item =
{
    .name               = "MP4 recording",
    .which_bar          = LV_TOP_BAR_ONLY,
    .update             = rec_update,
    .preferred_position = 50,
    .priority           = 10,
};

static void all_i_task(void * unused)
{
    TASK_LOOP
    {
        all_i_step();
        rec_step();
        msleep(100);
    }
}

TASK_CREATE("h264_task", all_i_task, 0, 0x1d, 0x1000);

static MENU_UPDATE_FUNC(all_i_update)
{
    volatile uint32_t * r = recorder();
    int rate = r ? allowed(r) : 0;
    if (all_i && rate) MENU_SET_VALUE("ALL-I, %d Mbit/s", rate);
    if (!is_movie_mode()) return;
    if (!rate)
        MENU_SET_WARNING(all_i ? MENU_WARN_NOT_WORKING : MENU_WARN_ADVICE, "Not for this movie type (%d, %d fps).", r ? (int) r[MVR_KIND] : -1, r ? (int) r[MVR_FPS] / 100 : 0);
    else if (all_i && r[MVR_GOP] != GOP_ALL_I)
        MENU_SET_WARNING(MENU_WARN_NOT_WORKING, "Not active yet.");
}

static struct menu_entry h264_menu[] =
{
    {
        .name       = "H.264 quality",
        .priv       = &all_i,
        .max        = 1,
        .update     = all_i_update,
        .choices    = CHOICES("Canon", "ALL-I"),
        .help       = "For Canon's normal MP4 movies, with sound. Not for RAW video.",
        .help2      = "As set in Canon's menu: IPB, 30 Mbit/s in 1080p at 24/25/30 fps.\n"
                      "Every frame complete: 3x the data, easier to edit.\n",
        .depends_on = DEP_MOVIE_MODE,
    },
};

static void h264_init()
{
    menu_add("Movie", h264_menu, COUNT(h264_menu));
    lvinfo_add_item(&rec_item);
}

INIT_FUNC("h264", h264_init);
