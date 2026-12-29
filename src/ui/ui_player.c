/*
 * Now Playing screen: title of the current track, its position in the folder queue, play state and
 * elapsed time, and previous / play-pause / stop / next buttons. Behind everything the centre shows either the
 * spectrum visualiser (ui_viz.h) or the embedded cover image (if any), dimmed; a tap on the centre switches.
 *
 * The audio engine plays on its own task and may move to another track at any time (auto-advance),
 * so this screen keeps no track state of its own: a 150 ms LVGL timer polls the engine and redraws
 * whatever changed.
 */
#include <string.h>
#include "audio.h"
#include "audio_art.h"
#include "pins.h"
#include "ui_nav.h"
#include "ui_screens.h"
#include "ui_theme.h"
#include "ui_viz.h"
#include "src/misc/cache/instance/lv_image_cache.h"

#define PATH_BYTES 352   /* matches the longest path the audio engine accepts */

/* Widgets and last drawn values of one Now Playing screen; freed when the screen is deleted */
typedef struct {
    lv_obj_t *title;
    lv_obj_t *position;           /* "3 / 12" in the folder queue */
    lv_obj_t *status;
    lv_obj_t *previous;
    lv_obj_t *toggle;             /* play / pause */
    lv_obj_t *stop;
    lv_obj_t *next;
    lv_obj_t *background;         /* cover art */
    lv_timer_t *timer;
    const audio_art_t *art;       /* cover currently shown, a reference held from audio_art_acquire() */
    lv_image_dsc_t image;         /* LVGL descriptor pointing at art->pixels */
    /* Last values drawn, so the timer only touches widgets that changed. Start invalid to force a draw. */
    unsigned track_id;
    unsigned seconds;
    audio_state_t state;
    int index, count;
} player_view_t;

bool ui_player_has_track(void)
{
    /* Radio and USB audio have their own screens */
    return audio_track(NULL, 0) != 0 && !audio_is_stream() && !audio_is_usb();
}

esp_err_t ui_player_open(const char *path)
{
    /* Re-opening the track that is already playing (or paused) just shows it, without a restart */
    char current[PATH_BYTES];
    audio_track(current, sizeof(current));
    audio_state_t state = audio_state();
    bool active = state == AUDIO_PLAYING || state == AUDIO_PAUSED || state == AUDIO_LOADING;
    if (strcmp(current, path) || !active) {
        esp_err_t err = audio_play(path);
        if (err != ESP_OK) return err;
    }
    ui_nav_open(SCREEN_PLAYER);
    return ESP_OK;
}

/* Play/pause button. When nothing is playing (stopped, finished, error) it plays the last track again. */
static void toggle_cb(lv_event_t *event)
{
    switch (audio_state()) {
    case AUDIO_PLAYING: audio_pause(true); break;
    case AUDIO_PAUSED: audio_pause(false); break;
    case AUDIO_LOADING: break;
    default: {
        char path[PATH_BYTES];
        if (audio_track(path, sizeof(path))) audio_play(path);
        break;
    }
    }
}

static void stop_cb(lv_event_t *event)
{
    audio_stop();
}

static void previous_cb(lv_event_t *event)
{
    audio_previous();
}

static void next_cb(lv_event_t *event)
{
    audio_next();
}

/* Detaches the cover from the image widget and gives the reference back to the art module */
static void release_art(player_view_t *view)
{
    if (!view->art) return;
    lv_image_set_src(view->background, NULL);
    /* LVGL caches decoded images by descriptor address; drop the entry before the pixels are freed */
    lv_image_cache_drop(&view->image);
    audio_art_release(view->art);
    view->art = NULL;
}

/* The cover is shown only if the track has one and the cover (not the visualiser) is chosen.
 * The control buttons are filled black only while the bars show (they sit on the bass bars, see control());
 * over the cover they stay ghost buttons. */
static void show_background(player_view_t *view)
{
    lv_obj_set_hidden(view->background, !(view->art && ui_viz_show_art()));
    lv_opa_t fill = ui_viz_show_art() ? LV_OPA_TRANSP : LV_OPA_COVER;
    lv_obj_t *buttons[] = {view->previous, view->toggle, view->stop, view->next};
    for (unsigned i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++)
        if (buttons[i]) lv_obj_set_style_bg_opa(buttons[i], fill, 0);
}

/* Visualiser tapped: cover <-> visualiser */
static void mode_cb(bool show_art, void *user)
{
    show_background(user);
}

/* Shows the cover of the current track, or hides the background if it has none (yet). The cover is
 * decoded by the audio task when the track opens, so it can appear a moment after the title. */
static void refresh_art(player_view_t *view)
{
    const audio_art_t *art = audio_art_acquire(view->track_id);
    if (art == view->art) {
        audio_art_release(art);   /* already shown: drop the extra reference just taken */
        return;
    }
    release_art(view);
    if (!art) {
        show_background(view);
        return;
    }
    view->art = art;
    view->image = (lv_image_dsc_t){
        .header = {
            .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
            .w = art->width, .h = art->height, .stride = art->width * sizeof(*art->pixels),
        },
        .data_size = (uint32_t)art->height * art->width * sizeof(*art->pixels),
        .data = (const uint8_t *)art->pixels,
    };
    lv_image_set_src(view->background, &view->image);
    show_background(view);
}

/* Enables or disables a button (disabled buttons are skipped by the knob and ignore taps) */
static void set_enabled(lv_obj_t *button, bool enabled)
{
    if (enabled) lv_obj_remove_state(button, LV_STATE_DISABLED);
    else lv_obj_add_state(button, LV_STATE_DISABLED);
}

/* Shows the file name (without folder) of the current track */
static void refresh_title(player_view_t *view)
{
    char path[PATH_BYTES];
    view->track_id = audio_track(path, sizeof(path));
    const char *name = strrchr(path, '/');
    lv_label_set_text(view->title, name ? name + 1 : path);
}

/* Timer callback: brings every widget in line with the audio engine */
static void refresh(lv_timer_t *timer)
{
    player_view_t *view = lv_timer_get_user_data(timer);

    /* A new id means a new track started (auto-advance, next/previous, or a pick in the Library) */
    if (audio_track(NULL, 0) != view->track_id) refresh_title(view);
    refresh_art(view);

    int index, count;
    audio_queue_position(&index, &count);
    if (index != view->index || count != view->count) {
        view->index = index;
        view->count = count;
        if (count > 1) lv_label_set_text_fmt(view->position, "%d / %d", index + 1, count);
        else lv_label_set_text(view->position, "");
    }

    audio_state_t state = audio_state();
    unsigned seconds = audio_elapsed_seconds();
    if (state == view->state && seconds == view->seconds) return;
    view->state = state;
    view->seconds = seconds;
    bool playing = state == AUDIO_PLAYING;
    bool loading = state == AUDIO_LOADING;
    bool active = playing || loading || state == AUDIO_PAUSED;
    const char *status = "Stopped";
    switch (state) {
    case AUDIO_LOADING: status = "Loading"; break;
    case AUDIO_PLAYING: status = "Playing"; break;
    case AUDIO_PAUSED: status = "Paused"; break;
    case AUDIO_FINISHED: status = "Finished"; break;
    case AUDIO_ERROR: status = "Could not play"; break;
    default: break;
    }
    lv_label_set_text_fmt(view->status, "%s  %u:%02u", status, seconds / 60, seconds % 60);
    lv_label_set_text(lv_obj_get_child(view->toggle, 0), playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    set_enabled(view->toggle, !loading);
    set_enabled(view->stop, active);
    /* "Previous" always works (it restarts the first track); "next" only if there is a next track */
    set_enabled(view->previous, count > 0);
    set_enabled(view->next, index + 1 < count);
}

/* Screen deleted: stop the timer and free the view together with its cover reference */
static void deleted_cb(lv_event_t *event)
{
    player_view_t *view = lv_event_get_user_data(event);
    if (view->timer) lv_timer_delete(view->timer);
    release_art(view);
    lv_free(view);
}

/* Creates one round control button with a symbol, centred x pixels from the middle of the row.
 * The row is too wide for the disc at this height, so the outer buttons sit on the bass bars (r 108..160 at
 * about 120 degrees). While the bars show, a black fill (set in show_background()) keeps them from showing
 * through the symbol: they pass behind the button. The theme's disabled look (a 50 % grey recolour of the
 * whole button) would turn that fill grey, so disabled buttons just get a dim symbol instead. */
static lv_obj_t *control(lv_obj_t *scr, const char *symbol, int x, lv_event_cb_t cb, player_view_t *view)
{
    lv_obj_t *button = lv_button_create(scr);
    theme_button(button);
    lv_obj_set_style_bg_color(button, THEME_BG, 0);
    lv_obj_set_style_recolor_opa(button, LV_OPA_TRANSP, LV_STATE_DISABLED);
    lv_obj_set_style_text_color(button, THEME_DIM, LV_STATE_DISABLED);
    lv_obj_set_size(button, 56, 48);
    lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
    lv_obj_align(button, LV_ALIGN_CENTER, x, 66);
    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, symbol);
    lv_obj_center(label);
    lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, view);
    lv_group_add_obj(lv_group_get_default(), button);
    return button;
}

lv_obj_t *ui_player_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* Cover art fills the screen behind the controls, darkened so the orange text stays readable */
    lv_obj_t *background = lv_image_create(scr);
    lv_obj_set_size(background, LCD_H_RES, LCD_V_RES);
    lv_obj_center(background);
    lv_image_set_inner_align(background, LV_IMAGE_ALIGN_COVER);
    lv_obj_set_style_image_recolor(background, THEME_BG, 0);
    lv_obj_set_style_image_recolor_opa(background, LV_OPA_60, 0);
    lv_obj_add_flag(background, LV_OBJ_FLAG_HIDDEN);
    ui_nav_add_back_button_to(scr, SCREEN_LIBRARY);

    /* Text column, every box kept clear of the visualiser's bars (geometry in ui_viz.h; y from the centre):
     *   heading   y -134..-118  in the bar-free top gap: 111 px of text, the gap is 114 px wide at y -118
     *   (hint)    y  -86..-70   ui_viz's cover-mode hint
     *   position  y  -62..-46   inside the disc
     *   title     y  -40..-8    inside the disc, two lines, 174 px wide
     *   status    y    0..16    inside the disc
     *   buttons   y   42..90    reach into the bar ring: opaque, so the bars pass behind them (see control()) */
    const int32_t line = lv_font_get_line_height(&lv_font_montserrat_14);   /* 16 px, the default label font */
    lv_obj_t *heading = lv_label_create(scr);
    lv_label_set_text(heading, LV_SYMBOL_AUDIO "  Now Playing");
    lv_obj_align(heading, LV_ALIGN_CENTER, 0, -126);

    player_view_t *view = lv_malloc(sizeof(*view));
    if (!view) return scr;
    *view = (player_view_t){
        .background = background, .seconds = (unsigned)-1, .state = (audio_state_t)-1, .index = -1, .count = -1,
    };
    /* Visualiser just above the cover (index 0), below the Back button and everything after it */
    lv_obj_move_to_index(ui_viz_create(scr, mode_cb, view), 1);

    view->position = lv_label_create(scr);
    lv_obj_set_width(view->position, ui_viz_text_width(-54 - line / 2, -54 + line / 2));
    lv_obj_set_style_text_align(view->position, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(view->position, THEME_DIM, 0);
    lv_label_set_text(view->position, "");
    lv_obj_align(view->position, LV_ALIGN_CENTER, 0, -54);

    /* Up to two lines, cut with "..." after that. The fixed height is what makes the dots work (with an
     * automatic height a long name would wrap on and run into the status line). Static rather than a
     * scrolling line, so a paused track does not keep the display busy. */
    view->title = lv_label_create(scr);
    lv_obj_set_size(view->title, ui_viz_text_width(-40, -40 + 2 * line), 2 * line);
    lv_obj_set_style_text_align(view->title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(view->title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(view->title, LV_ALIGN_CENTER, 0, -40 + line);
    refresh_title(view);

    view->status = lv_label_create(scr);
    lv_obj_align(view->status, LV_ALIGN_CENTER, 0, line / 2);

    /* Four buttons in a row; the row (x -124..124) fits inside the circle at this height */
    view->previous = control(scr, LV_SYMBOL_PREV, -96, previous_cb, view);
    view->toggle = control(scr, LV_SYMBOL_PLAY, -32, toggle_cb, view);
    view->stop = control(scr, LV_SYMBOL_STOP, 32, stop_cb, view);
    view->next = control(scr, LV_SYMBOL_NEXT, 96, next_cb, view);
    show_background(view);   /* button fill for the current mode */

    view->timer = lv_timer_create(refresh, 150, view);
    lv_obj_add_event_cb(scr, deleted_cb, LV_EVENT_DELETE, view);
    if (view->timer) refresh(view->timer);
    return scr;
}
