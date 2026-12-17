#include <string.h>
#include "audio.h"
#include "audio_art.h"
#include "pins.h"
#include "ui_nav.h"
#include "ui_screens.h"
#include "ui_theme.h"
#include "src/misc/cache/instance/lv_image_cache.h"

typedef struct {
    lv_obj_t *status;
    lv_obj_t *toggle;
    lv_obj_t *stop;
    lv_obj_t *background;
    lv_timer_t *timer;
    const audio_art_t *art;
    lv_image_dsc_t image;
    unsigned track_id;
    unsigned seconds;
    audio_state_t state;
} player_view_t;

static char track_path[352];
static unsigned track_id;

bool ui_player_has_track(void)
{
    return track_path[0] != '\0';
}

esp_err_t ui_player_open(const char *path)
{
    audio_state_t state = audio_state();
    if (strcmp(track_path, path) || (state != AUDIO_PLAYING && state != AUDIO_PAUSED && state != AUDIO_LOADING)) {
        esp_err_t err = audio_play(path, &track_id);
        if (err != ESP_OK) return err;
        strlcpy(track_path, path, sizeof(track_path));
    }
    ui_nav_open(SCREEN_PLAYER);
    return ESP_OK;
}

static void toggle_cb(lv_event_t *event)
{
    player_view_t *view = lv_event_get_user_data(event);
    switch (audio_state()) {
    case AUDIO_PLAYING: audio_pause(true); break;
    case AUDIO_PAUSED: audio_pause(false); break;
    case AUDIO_LOADING: break;
    default:
        if (audio_play(track_path, &track_id) == ESP_OK) view->track_id = track_id;
        break;
    }
}

static void stop_cb(lv_event_t *event)
{
    audio_stop();
}

static void release_art(player_view_t *view)
{
    if (!view->art) return;
    lv_image_set_src(view->background, NULL);
    lv_image_cache_drop(&view->image);
    audio_art_release(view->art);
    view->art = NULL;
}

static void refresh_art(player_view_t *view)
{
    const audio_art_t *art = audio_art_acquire(view->track_id);
    if (art == view->art) {
        audio_art_release(art);
        return;
    }
    release_art(view);
    if (!art) {
        lv_obj_add_flag(view->background, LV_OBJ_FLAG_HIDDEN);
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
    lv_obj_remove_flag(view->background, LV_OBJ_FLAG_HIDDEN);
}

static void refresh(lv_timer_t *timer)
{
    player_view_t *view = lv_timer_get_user_data(timer);
    refresh_art(view);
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
    case AUDIO_ERROR: status = "Could not play MP3"; break;
    default: break;
    }
    lv_label_set_text_fmt(view->status, "%s  %u:%02u", status, seconds / 60, seconds % 60);
    lv_label_set_text(lv_obj_get_child(view->toggle, 0), playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    if (loading) lv_obj_add_state(view->toggle, LV_STATE_DISABLED);
    else lv_obj_remove_state(view->toggle, LV_STATE_DISABLED);
    if (active) lv_obj_remove_state(view->stop, LV_STATE_DISABLED);
    else lv_obj_add_state(view->stop, LV_STATE_DISABLED);
}

static void deleted_cb(lv_event_t *event)
{
    player_view_t *view = lv_event_get_user_data(event);
    if (view->timer) lv_timer_delete(view->timer);
    release_art(view);
    lv_free(view);
}

static lv_obj_t *control(lv_obj_t *scr, const char *symbol, int x, lv_event_cb_t cb, player_view_t *view)
{
    lv_obj_t *button = lv_button_create(scr);
    theme_button(button);
    lv_obj_set_size(button, 66, 48);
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

    lv_obj_t *background = lv_image_create(scr);
    lv_obj_set_size(background, LCD_H_RES, LCD_V_RES);
    lv_obj_center(background);
    lv_image_set_inner_align(background, LV_IMAGE_ALIGN_COVER);
    lv_obj_set_style_image_recolor(background, THEME_BG, 0);
    lv_obj_set_style_image_recolor_opa(background, LV_OPA_60, 0);
    lv_obj_add_flag(background, LV_OBJ_FLAG_HIDDEN);
    ui_nav_add_back_button_to(scr, SCREEN_LIBRARY);

    lv_obj_t *heading = lv_label_create(scr);
    lv_label_set_text(heading, LV_SYMBOL_AUDIO "  Now Playing");
    lv_obj_align(heading, LV_ALIGN_CENTER, 0, -88);
    lv_obj_t *title = lv_label_create(scr);
    lv_obj_set_width(title, 230);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    const char *name = strrchr(track_path, '/');
    lv_label_set_text(title, name ? name + 1 : track_path);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, -40);

    player_view_t *view = lv_malloc(sizeof(*view));
    if (!view) return scr;
    *view = (player_view_t){.seconds = (unsigned)-1, .background = background, .track_id = track_id};
    view->status = lv_label_create(scr);
    lv_obj_align(view->status, LV_ALIGN_CENTER, 0, 7);
    view->toggle = control(scr, LV_SYMBOL_PLAY, -43, toggle_cb, view);
    view->stop = control(scr, LV_SYMBOL_STOP, 43, stop_cb, view);
    view->timer = lv_timer_create(refresh, 150, view);
    lv_obj_add_event_cb(scr, deleted_cb, LV_EVENT_DELETE, view);
    if (view->timer) refresh(view->timer);
    return scr;
}
