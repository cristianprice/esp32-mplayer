/* Internet radio screens: the station list (SCREEN_RADIO) and the station player (SCREEN_RADIO_PLAY).
 * See ui_screens.h, radio/stations.h (list file) and radio/stream.h (download).
 *
 * Playback itself runs in the audio task (audio_play_stream), so the radio keeps playing when these screens
 * are left or the display turns off; the knob turns the volume while it plays, as for music. The player screen
 * has the round spectrum visualiser (ui_viz.h) behind its text. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "ui_viz.h"
#include "audio.h"
#include "stream.h"
#include "stations.h"
#include "net.h"

#define REFRESH_MS 250   /* player screen: status/title/buffer update period */

/* The station last started from the list. Kept across screens so the player can show it and restart it. */
static station_t now;

/* ---------------------------------------------------------------- player screen */

static lv_obj_t *player_scr;   /* to ignore stale delete events after reopening */
static lv_obj_t *genre_label, *name_label, *title_label, *status_label, *buffer_arc, *toggle_label;
static lv_timer_t *refresh_timer;

/* True while our station is the audio engine's current track and has not stopped or failed */
static bool radio_active(void)
{
    audio_state_t st = audio_state();
    return audio_is_stream() && (st == AUDIO_PLAYING || st == AUDIO_LOADING || st == AUDIO_PAUSED);
}

/* Play/stop button. Stop really stops (closes the connection) rather than pausing: a paused live stream
 * would only fall behind and be dropped by the server anyway. */
static void toggle_cb(lv_event_t *e)
{
    if (radio_active()) audio_stop();
    else if (now.url[0]) audio_play_stream(now.url);
}

/* Brings the labels, the button symbol and the buffer arc up to date */
static void refresh_cb(lv_timer_t *t)
{
    bool active = radio_active();
    audio_state_t st = audio_state();
    char text[128];

    /* Song title from the ICY metadata; stations without metadata just show nothing */
    stream_title(text, sizeof(text));
    if (strcmp(lv_label_get_text(title_label), text)) lv_label_set_text(title_label, text);

    size_t buffered = stream_buffered();
    int fill = (int)(buffered * 100 / stream_capacity());
    lv_arc_set_value(buffer_arc, active ? fill : 0);

    if (!audio_is_stream() || st == AUDIO_IDLE) {
        lv_label_set_text(status_label, "Stopped");
    } else if (st == AUDIO_ERROR) {
        lv_label_set_text(status_label, net_ip()[0] ? "Station unavailable" : "No Wi-Fi connection");
    } else if (st == AUDIO_LOADING) {
        /* Before the first connection there is nothing buffered yet: say what is really happening */
        if (stream_status() == STREAM_CONNECTING) lv_label_set_text(status_label, "Connecting...");
        else lv_label_set_text_fmt(status_label, "Buffering %d%%", (int)LV_MIN(100, buffered * 100 / STREAM_PREBUFFER));
    } else {
        unsigned s = audio_elapsed_seconds();
        if (s >= 3600) lv_label_set_text_fmt(status_label, "Live  %u:%02u:%02u", s / 3600, s / 60 % 60, s % 60);
        else lv_label_set_text_fmt(status_label, "Live  %u:%02u", s / 60, s % 60);
    }
    lv_label_set_text(toggle_label, active ? LV_SYMBOL_STOP : LV_SYMBOL_PLAY);
}

static void player_deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != player_scr) return;
    lv_timer_delete(refresh_timer);
    refresh_timer = NULL;
    player_scr = NULL;
}

lv_obj_t *ui_radio_play_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    if (refresh_timer) lv_timer_delete(refresh_timer);   /* previous screen not deleted yet */
    player_scr = scr;
    lv_obj_add_event_cb(scr, player_deleted_cb, LV_EVENT_DELETE, NULL);

    /* Spectrum visualiser behind everything. The radio has no cover, so cover mode leaves the centre empty
     * apart from the visualiser's own "Tap for visualiser" hint, which fades after a few seconds. */
    ui_viz_create(scr, NULL, NULL);

    /* Buffer gauge around the rim: how full the download buffer is (empty = about to stutter) */
    buffer_arc = lv_arc_create(scr);
    lv_obj_set_size(buffer_arc, 340, 340);
    lv_obj_center(buffer_arc);
    lv_arc_set_rotation(buffer_arc, 135);
    lv_arc_set_bg_angles(buffer_arc, 0, 270);
    lv_arc_set_range(buffer_arc, 0, 100);
    lv_obj_set_style_arc_width(buffer_arc, 6, LV_PART_MAIN);
    lv_obj_set_style_arc_width(buffer_arc, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(buffer_arc, lv_color_hex(0x2A1800), LV_PART_MAIN);
    lv_obj_set_style_arc_color(buffer_arc, THEME_DIM, LV_PART_INDICATOR);
    lv_obj_remove_style(buffer_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(buffer_arc, LV_OBJ_FLAG_CLICKABLE);   /* display only */
    lv_group_remove_obj(buffer_arc);                           /* not a knob target either */

    /* Text column, every box kept clear of the visualiser's bars (geometry in ui_viz.h; y from the centre):
     *   genre    y -132..-116  in the bar-free top gap, 112 px wide there (cut with "..." beyond)
     *   (hint)   y  -86..-70   ui_viz's cover-mode hint
     *   name     y  -58..-28   inside the disc, 152 px wide, scrolls when longer
     *   title    y  -22..22    inside the disc, two lines of 186 px, cut with "..." beyond
     *   status   y   28..44    inside the disc
     *   toggle   y   48..96    48 px circle: inside the disc rim, clear of the 152-degree bars (34 px from its
     *                          centre) and of the Back button (top y 110, touch area from y 104) */
    const int32_t line14 = lv_font_get_line_height(&lv_font_montserrat_14);   /* 16 */
    const int32_t line20 = lv_font_get_line_height(&lv_font_montserrat_20);   /* 22 */
    const int32_t line28 = lv_font_get_line_height(&lv_font_montserrat_28);   /* 30 */

    /* Genre comes from radio.json, so it can be any length: one line, cut to the gap's width */
    genre_label = lv_label_create(scr);
    lv_obj_set_size(genre_label, ui_viz_gap_width(-116), line14);
    lv_label_set_long_mode(genre_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(genre_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(genre_label, THEME_DIM, 0);
    lv_label_set_text(genre_label, now.genre[0] ? now.genre : "Radio");
    lv_obj_align(genre_label, LV_ALIGN_CENTER, 0, -116 - line14 / 2);

    /* Station name: scrolls sideways when it is wider than the disc allows at that height */
    name_label = lv_label_create(scr);
    lv_obj_set_width(name_label, ui_viz_text_width(-58, -58 + line28));
    lv_label_set_long_mode(name_label, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(name_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(name_label, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(name_label, THEME_ACCENT, 0);
    lv_label_set_text(name_label, now.name);
    lv_obj_align(name_label, LV_ALIGN_CENTER, 0, -58 + line28 / 2);

    /* Song title: up to two lines, cut with "..." beyond that */
    title_label = lv_label_create(scr);
    lv_obj_set_size(title_label, ui_viz_text_width(-line20, line20), 2 * line20);
    lv_label_set_long_mode(title_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(title_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(title_label, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(title_label, THEME_TEXT, 0);
    lv_label_set_text(title_label, "");
    lv_obj_align(title_label, LV_ALIGN_CENTER, 0, 0);

    status_label = lv_label_create(scr);
    lv_obj_set_width(status_label, ui_viz_text_width(28, 28 + line14));
    lv_obj_set_style_text_align(status_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_label, THEME_DIM, 0);
    lv_label_set_text(status_label, "");
    lv_obj_align(status_label, LV_ALIGN_CENTER, 0, 28 + line14 / 2);

    lv_obj_t *toggle = lv_button_create(scr);
    lv_obj_set_size(toggle, 48, 48);
    lv_obj_set_style_radius(toggle, LV_RADIUS_CIRCLE, 0);
    theme_button(toggle);
    toggle_label = lv_label_create(toggle);
    lv_obj_set_style_text_font(toggle_label, &lv_font_montserrat_28, 0);
    lv_obj_center(toggle_label);
    lv_obj_add_event_cb(toggle, toggle_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_align(toggle, LV_ALIGN_CENTER, 0, 72);

    ui_nav_add_back_button_to(scr, SCREEN_RADIO);
    refresh_timer = lv_timer_create(refresh_cb, REFRESH_MS, NULL);
    refresh_cb(refresh_timer);
    return scr;
}

/* ---------------------------------------------------------------- station list */

static station_t *stations;
static int n_stations;
static lv_obj_t *list_scr;

/* Tap on a station: user data is its index. Starting the station that already plays just shows it. */
static void pick_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    bool same = radio_active() && !strcmp(now.url, stations[i].url);
    now = stations[i];
    if (!same) audio_play_stream(now.url);
    ui_nav_open(SCREEN_RADIO_PLAY);
}

static void now_playing_cb(lv_event_t *e)
{
    ui_nav_open(SCREEN_RADIO_PLAY);
}

static void list_deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != list_scr) return;   /* stale screen deleted after reopening */
    free(stations);
    stations = NULL;
    n_stations = 0;
}

/* One list button, styled like the other lists */
static lv_obj_t *add_button(lv_obj_t *list, const char *symbol, const char *text)
{
    lv_obj_t *b = lv_list_add_button(list, symbol, text);
    theme_button(b);
    lv_obj_set_style_radius(b, 12, 0);   /* buttons join the default (knob) group by themselves */
    return b;
}

lv_obj_t *ui_radio_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    free(stations);   /* a previous list screen may not have been deleted yet */
    stations = NULL;
    list_scr = scr;
    lv_obj_add_event_cb(scr, list_deleted_cb, LV_EVENT_DELETE, NULL);

    lv_obj_t *title = lv_label_create(scr);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(title, THEME_ACCENT, 0);
    lv_label_set_text(title, "Radio");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 30);

    if (!net_ip()[0]) {
        lv_obj_t *warn = lv_label_create(scr);
        lv_obj_set_style_text_color(warn, THEME_DIM, 0);
        lv_label_set_text(warn, "No Wi-Fi connection");
        lv_obj_align(warn, LV_ALIGN_TOP_MID, 0, 64);
    }

    lv_obj_t *list = lv_list_create(scr);
    lv_obj_set_size(list, 250, 190);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 84);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_row(list, 6, 0);

    esp_err_t err = stations_load(&stations, &n_stations);
    lv_obj_t *first = NULL;
    if (radio_active() && now.name[0]) first = add_button(list, LV_SYMBOL_PLAY, now.name);
    if (first) lv_obj_add_event_cb(first, now_playing_cb, LV_EVENT_CLICKED, NULL);

    if (err != ESP_OK || n_stations == 0) {
        lv_obj_t *l = lv_label_create(scr);
        lv_obj_set_width(l, 240);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(l, err == ESP_ERR_NOT_FOUND ? "No SD card\n(stations are kept in radio.json)"
                                                      : "No stations in radio.json\non the SD card");
        lv_obj_align(l, LV_ALIGN_CENTER, 0, 20);
    } else {
        const char *genre = NULL;   /* a header line whenever the genre changes (the file is grouped) */
        for (int i = 0; i < n_stations; i++) {
            if (stations[i].genre[0] && (!genre || strcmp(genre, stations[i].genre))) {
                genre = stations[i].genre;
                lv_obj_t *h = lv_list_add_text(list, genre);
                lv_obj_set_style_bg_opa(h, LV_OPA_TRANSP, 0);
                lv_obj_set_style_text_color(h, THEME_DIM, 0);
            }
            lv_obj_t *b = add_button(list, LV_SYMBOL_AUDIO, stations[i].name);
            lv_obj_add_event_cb(b, pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
            if (!first) first = b;
        }
    }
    if (first) lv_group_focus_obj(first);

    ui_nav_add_back_button(scr);
    return scr;
}
