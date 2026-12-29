/* Video screens: a list of the videos on the SD card and a full-screen player. See ui_screens.h and video.h.
 *
 * Videos are looked for in VIDEO_DIRS (the vendor's sample card uses /mjpeg); any supported file elsewhere
 * can be opened from the Library. The player shows decoded frames through an lv_image whose source is
 * switched between two descriptors, one per decoder buffer, every time the engine has a new frame.
 * The sound plays through the audio engine (video.h); while a video plays the knob is the volume (ui.c), and
 * a note from the engine (e.g. "Playing without sound") is shown for a few seconds. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "misc/cache/instance/lv_image_cache.h"   /* lv_image_cache_drop() (not in lvgl.h) */
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "library.h"
#include "video.h"
#include "audio.h"
#include "idle.h"

#define MAX_VIDEOS      100
#define FRAME_POLL_MS   5       /* how often the UI looks for a new frame: well below any frame period */
#define CONTROLS_MS     1000    /* playing: on-screen controls start fading after this long without a touch */
#define FADE_MS         250     /* duration of the fade-out */
#define KEEP_AWAKE_MS   1000    /* playing: how often the idle timer is reset so the screen stays on */
#define NOTE_MS         3000    /* how long a note such as "Playing without sound" stays */

static const char *const VIDEO_DIRS[] = {"/sdcard/video", "/sdcard/mjpeg"};
#define N_VIDEO_DIRS (sizeof(VIDEO_DIRS) / sizeof(VIDEO_DIRS[0]))

/* ---------------------------------------------------------------- player screen */

static char play_path[256];                 /* file chosen by ui_video_open() */
static screen_id_t play_back = SCREEN_VIDEO;  /* where Back returns to */

static lv_obj_t *play_scr;                  /* the player screen, to ignore stale delete events */
static lv_obj_t *vimg;                      /* the picture */
static lv_obj_t *msg;                       /* error text in the middle */
static lv_obj_t *controls[3];               /* title, play/pause button, back button: shown/hidden together */
static lv_obj_t *play_label;                /* symbol inside the play/pause button */
static lv_timer_t *frame_timer;
static lv_image_dsc_t vdsc[2];              /* one descriptor per decoder buffer */
static bool controls_on;                    /* false once the fade-out has started */
static uint32_t controls_since;             /* lv_tick time the controls were last shown/used */
static uint32_t last_wake;                  /* lv_tick time of the last idle_wake() */
static video_state_t last_state;
static bool open_failed;                    /* the file was refused: no play button, explanation shown */
static uint32_t note_until;                 /* lv_tick time the engine's note (e.g. no sound) goes away; 0 = none */

void ui_video_open(const char *path, screen_id_t back)
{
    snprintf(play_path, sizeof(play_path), "%s", path);
    play_back = back;
    ui_nav_open(SCREEN_VIDEO_PLAY);
}

static void set_opa_cb(void *obj, int32_t v)
{
    lv_obj_set_style_opa(obj, (lv_opa_t)v, 0);
}

/* End of the fade: hide for real, so the invisible buttons can no longer be tapped or focused */
static void faded_cb(lv_anim_t *a)
{
    lv_obj_add_flag(a->var, LV_OBJ_FLAG_HIDDEN);
}

/* Shows the controls at once, or fades them out over FADE_MS */
static void show_controls(bool on)
{
    controls_on = on;
    controls_since = lv_tick_get();
    for (int i = 0; i < 3; i++) {
        lv_obj_t *o = controls[i];
        lv_anim_delete(o, set_opa_cb);                 /* cancel a fade in progress */
        if (o == controls[1] && open_failed) continue; /* nothing to play: the button stays hidden */
        if (on) {
            lv_obj_set_style_opa(o, LV_OPA_COVER, 0);
            lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, o);
        lv_anim_set_exec_cb(&a, set_opa_cb);
        lv_anim_set_values(&a, lv_obj_get_style_opa(o, 0), LV_OPA_TRANSP);
        lv_anim_set_duration(&a, FADE_MS);
        lv_anim_set_completed_cb(&a, faded_cb);
        lv_anim_start(&a);
    }
}

/* Starts (or restarts) the chosen file. Music is paused first: the SD card and the knob (which turns the
 * volume while music plays) are both needed by the video. */
static void start(void)
{
    if (audio_state() == AUDIO_PLAYING) audio_pause(true);
    lv_label_set_text(msg, "");
    open_failed = video_open(play_path) != ESP_OK;
    note_until = 0;
    if (!open_failed && video_note_text()) {
        /* e.g. "Playing without sound: ..." - shown for NOTE_MS above the picture */
        lv_label_set_text(msg, video_note_text());
        note_until = lv_tick_get() + NOTE_MS;
        if (!note_until) note_until = 1;   /* 0 means "no note" */
    }
    if (open_failed) {
        /* e.g. an H.264 MP4: the engine explains why and how to convert; centred where the button was */
        const char *why = video_error_text();
        lv_label_set_text(msg, why ? why : "Cannot open this video");
        lv_obj_align(msg, LV_ALIGN_CENTER, 0, 0);
        lv_obj_set_hidden(controls[1], true);
    }
}

/* Play/pause button; once the video has ended it becomes "play again". */
static void play_cb(lv_event_t *e)
{
    switch (video_state()) {
    case VIDEO_PLAYING: video_pause(true); break;
    case VIDEO_PAUSED:  video_pause(false); break;
    default:
        lv_image_set_src(vimg, NULL);   /* the old frame's buffer is freed by the restart */
        start();
        break;
    }
    show_controls(true);
}

/* Tap on the picture toggles the controls */
static void tap_cb(lv_event_t *e)
{
    show_controls(!controls_on);
}

/* Knob moved the focus to one of the controls: make sure they are visible */
static void focus_cb(lv_event_t *e)
{
    show_controls(true);
}

/* Runs every FRAME_POLL_MS: shows a newly decoded frame, follows state changes, hides the controls and keeps
 * the screen awake while playing. */
static void frame_cb(lv_timer_t *t)
{
    video_frame_t f;
    if (video_take_frame(&f)) {
        lv_image_dsc_t *d = &vdsc[f.index];
        memset(d, 0, sizeof(*d));
        d->header.magic = LV_IMAGE_HEADER_MAGIC;
        d->header.cf = LV_COLOR_FORMAT_RGB565;
        d->header.w = f.width;
        d->header.h = f.height;
        d->header.stride = f.stride;
        d->data = f.data;
        d->data_size = f.size;
        lv_image_cache_drop(d);         /* same descriptor, new pixels: make sure nothing stale is reused */
        lv_image_set_src(vimg, d);
        /* Frames larger than the screen are shrunk to fit (slower: done by the CPU for every frame) */
        lv_image_set_inner_align(vimg, f.width > 360 || f.height > 360 ? LV_IMAGE_ALIGN_CONTAIN
                                                                       : LV_IMAGE_ALIGN_CENTER);
    }

    video_state_t st = video_state();
    uint32_t now = lv_tick_get();
    if (note_until && (int32_t)(now - note_until) >= 0) {
        note_until = 0;
        if (st == VIDEO_PLAYING || st == VIDEO_PAUSED) lv_label_set_text(msg, "");   /* errors stay */
    }
    if (st != last_state) {
        last_state = st;
        lv_label_set_text(play_label, st == VIDEO_PLAYING ? LV_SYMBOL_PAUSE
                                      : st == VIDEO_PAUSED ? LV_SYMBOL_PLAY : LV_SYMBOL_REFRESH);
        if (st == VIDEO_ERROR) lv_label_set_text(msg, "Cannot play this video\n(Motion-JPEG only)");
        if (st != VIDEO_PLAYING) show_controls(true);
    }
    if (st == VIDEO_PLAYING) {
        if (now - last_wake >= KEEP_AWAKE_MS) {
            idle_wake();
            last_wake = now;
        }
        if (controls_on && now - controls_since >= CONTROLS_MS) {
            show_controls(false);
        }
    }
}

/* Screen deleted: stop the timer and the engine (which frees the frame buffers the image points to). */
static void play_deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != play_scr) return;
    if (frame_timer) lv_timer_delete(frame_timer);
    frame_timer = NULL;
    lv_image_set_src(vimg, NULL);
    video_close();
    vimg = msg = play_label = NULL;
    memset(controls, 0, sizeof(controls));
}

lv_obj_t *ui_video_play_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    play_scr = scr;
    lv_obj_add_event_cb(scr, play_deleted_cb, LV_EVENT_DELETE, NULL);

    vimg = lv_image_create(scr);
    lv_obj_set_size(vimg, 360, 360);
    lv_obj_center(vimg);
    lv_obj_add_flag(vimg, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(vimg, tap_cb, LV_EVENT_CLICKED, NULL);

    msg = lv_label_create(scr);
    lv_obj_set_width(msg, 240);
    lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(msg, LV_ALIGN_CENTER, 0, -60);
    lv_label_set_text(msg, "");

    /* File name at the top, on a translucent background so it stays readable over the picture */
    lv_obj_t *title = lv_label_create(scr);
    const char *slash = strrchr(play_path, '/');
    lv_label_set_text(title, slash ? slash + 1 : play_path);
    lv_obj_set_width(title, 200);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_bg_color(title, THEME_BG, 0);
    lv_obj_set_style_bg_opa(title, LV_OPA_60, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 24);

    /* Big round play/pause button in the middle, semi-transparent like the photo arrows */
    lv_obj_t *play = lv_button_create(scr);
    lv_obj_set_size(play, 72, 72);
    lv_obj_center(play);
    lv_obj_set_style_radius(play, LV_RADIUS_CIRCLE, 0);
    theme_button(play);
    lv_obj_set_style_bg_color(play, THEME_BG, 0);
    lv_obj_set_style_bg_opa(play, LV_OPA_50, 0);
    play_label = lv_label_create(play);
    lv_obj_set_style_text_font(play_label, &lv_font_montserrat_28, 0);
    lv_label_set_text(play_label, LV_SYMBOL_PAUSE);
    lv_obj_center(play_label);
    lv_obj_add_event_cb(play, play_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(play, focus_cb, LV_EVENT_FOCUSED, NULL);

    lv_obj_t *back = ui_nav_add_back_button_to(scr, play_back);
    lv_obj_add_event_cb(back, focus_cb, LV_EVENT_FOCUSED, NULL);

    controls[0] = title;
    controls[1] = play;
    controls[2] = back;
    show_controls(true);

    last_state = VIDEO_PLAYING;
    last_wake = lv_tick_get();
    start();
    frame_timer = lv_timer_create(frame_cb, FRAME_POLL_MS, NULL);
    return scr;
}

/* ---------------------------------------------------------------- list screen */

/* Videos found in VIDEO_DIRS: folder index + file name (kept small, paths are built when one is picked) */
typedef struct {
    uint8_t dir;
    char name[sizeof(((lib_entry_t *)0)->name)];
} video_entry_t;

static video_entry_t *videos;
static int n_videos;
static lv_obj_t *list_scr;   /* the list screen owning videos[] */

static void load_videos(void)
{
    free(videos);
    videos = heap_caps_malloc(MAX_VIDEOS * sizeof(video_entry_t), MALLOC_CAP_SPIRAM);
    n_videos = 0;
    if (!videos) return;
    for (int d = 0; d < N_VIDEO_DIRS; d++) {
        lib_entry_t *all = NULL;
        int count = 0;
        if (library_list(VIDEO_DIRS[d], MAX_VIDEOS, &all, &count) != ESP_OK) continue;
        for (int i = 0; i < count && n_videos < MAX_VIDEOS; i++) {
            if (all[i].is_dir || !video_is_supported(all[i].name)) continue;
            videos[n_videos].dir = d;
            strcpy(videos[n_videos].name, all[i].name);
            n_videos++;
        }
        library_free(all);
    }
}

/* Tap on a list entry: user data is the index into videos[] */
static void pick_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    char path[sizeof(play_path)];
    snprintf(path, sizeof(path), "%s/%s", VIDEO_DIRS[videos[i].dir], videos[i].name);
    ui_video_open(path, SCREEN_VIDEO);
}

static void list_deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != list_scr) return;   /* stale screen deleted after reopening */
    free(videos);
    videos = NULL;
    n_videos = 0;
}

lv_obj_t *ui_video_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    list_scr = scr;
    lv_obj_add_event_cb(scr, list_deleted_cb, LV_EVENT_DELETE, NULL);

    lv_obj_t *title = lv_label_create(scr);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(title, THEME_ACCENT, 0);
    lv_label_set_text(title, "Video");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 30);

    lv_obj_t *list = lv_list_create(scr);
    lv_obj_set_size(list, 250, 190);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 80);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_row(list, 6, 0);

    load_videos();
    lv_group_t *g = lv_group_get_default();
    if (n_videos == 0) {
        lv_obj_t *l = lv_label_create(scr);
        lv_obj_set_width(l, 240);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(l, "No videos in /video or /mjpeg on the SD card\n(Motion-JPEG .avi / .mp4 / .mov / .mjpeg)");
        lv_obj_align(l, LV_ALIGN_CENTER, 0, 0);
    } else {
        for (int i = 0; i < n_videos; i++) {
            lv_obj_t *b = lv_list_add_button(list, LV_SYMBOL_VIDEO, videos[i].name);
            theme_button(b);
            lv_obj_set_style_radius(b, 12, 0);
            lv_obj_add_event_cb(b, pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
            lv_group_add_obj(g, b);
        }
        lv_group_focus_obj(lv_obj_get_child(list, 0));
    }

    ui_nav_add_back_button(scr);
    return scr;
}
