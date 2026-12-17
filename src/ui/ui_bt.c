/* Bluetooth speaker screen (SCREEN_BT). See ui_screens.h and bt/bt.h.
 *
 * Top: an on/off button for the speaker mode and a status line. While no phone is connected: a Scan button
 * and the phones it found; tapping one connects (the phone then asks to pair). While connected: the track
 * the phone reports and previous / play-pause / next, sent to the phone over AVRCP. The playback itself runs in the audio task, so it continues when this screen is left;
 * the knob turns the volume while audio plays (and the phone's volume slider follows). */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "audio.h"
#include "bt.h"

#define REFRESH_MS 300

static lv_obj_t *scr_self;   /* to ignore stale delete events after reopening */
static lv_obj_t *power_label, *status_label, *hint_label, *title_label, *artist_label, *controls, *toggle_label;
static lv_obj_t *scan_btn, *scan_label, *found_list;
static lv_timer_t *refresh_timer;
/* What the list currently shows, so it is rebuilt only when the scan results change */
static bt_found_t shown[BT_MAX_FOUND];
static int shown_n = -1;

/* True while the phone's audio is what the DAC is playing */
static bool playing_here(void)
{
    audio_state_t st = audio_state();
    return audio_is_bt() && (st == AUDIO_PLAYING || st == AUDIO_LOADING);
}

static void power_cb(lv_event_t *e)
{
    bt_set_mode(bt_mode() == BT_MODE_OFF ? BT_MODE_SPEAKER : BT_MODE_OFF);
}

/* Play/pause. If the phone is still sending but local music took over the DAC, the first tap switches the
 * DAC back to the phone; otherwise the command goes to the phone. */
static void toggle_cb(lv_event_t *e)
{
    if (bt_sink_active() && !playing_here()) audio_play_bt();
    else if (bt_remote_playing() || bt_sink_active()) bt_remote_command(BT_CMD_PAUSE);
    else bt_remote_command(BT_CMD_PLAY);
}

static void previous_cb(lv_event_t *e)
{
    bt_remote_command(BT_CMD_PREVIOUS);
}

static void next_cb(lv_event_t *e)
{
    bt_remote_command(BT_CMD_NEXT);
}

static void scan_cb(lv_event_t *e)
{
    bt_scan();
}

/* A phone in the list: the index into shown[] is the user data */
static void phone_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < shown_n) bt_connect(shown[i].bda);
}

/* Name to show for a scan result: its name, or the address until the name is known */
static void found_label(const bt_found_t *f, char *out, size_t n)
{
    if (f->name[0]) snprintf(out, n, "%s", f->name);
    else snprintf(out, n, "%02X:%02X:%02X:%02X:%02X:%02X", f->bda[0], f->bda[1], f->bda[2], f->bda[3], f->bda[4],
                  f->bda[5]);
}

/* Rebuilds the phone list if the scan results changed since the last refresh */
static void refresh_list(void)
{
    bt_found_t now[BT_MAX_FOUND];
    int n = bt_found(now, BT_MAX_FOUND);
    if (n == shown_n && !memcmp(now, shown, n * sizeof(now[0]))) return;
    memcpy(shown, now, n * sizeof(now[0]));
    shown_n = n;
    lv_obj_clean(found_list);
    for (int i = 0; i < n; i++) {
        char text[sizeof(now[0].name) + 8];
        found_label(&now[i], text, sizeof(text));
        lv_obj_t *b = lv_button_create(found_list);
        lv_obj_set_size(b, lv_pct(100), 40);
        theme_button(b);
        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_width(l, lv_pct(100));
        lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
        lv_label_set_text_fmt(l, LV_SYMBOL_CALL "  %s", text);
        lv_obj_center(l);
        lv_obj_add_event_cb(b, phone_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
}

/* Shows or hides an object */
static void show(lv_obj_t *obj, bool visible)
{
    if (visible) lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

/* Sets a label's text only when it changed (avoids needless redraws and restarting scroll animations) */
static void set_text(lv_obj_t *label, const char *text)
{
    if (strcmp(lv_label_get_text(label), text)) lv_label_set_text(label, text);
}

static void refresh_cb(lv_timer_t *t)
{
    bt_state_t st = bt_state();
    char peer[64], title[128], artist[96], line[96];
    bt_peer_name(peer, sizeof(peer));
    bt_track_info(title, sizeof(title), artist, sizeof(artist));

    set_text(power_label, bt_mode() == BT_MODE_OFF ? "Speaker: Off" : "Speaker: On");
    const char *status = "", *hint = "";
    switch (st) {
    case BT_STATE_OFF:
        status = "Bluetooth is off";
        hint = "Turn it on to play from your phone";
        break;
    case BT_STATE_STARTING:
        status = bt_mode() == BT_MODE_OFF ? "Switching off..." : "Starting...";
        break;
    case BT_STATE_WAITING:
        if (bt_scanning()) status = "Searching for phones...";
        else if (bt_connect_failed()) status = "Could not connect";
        else status = "Not connected";
        break;
    case BT_STATE_CONNECTING:
        status = "Connecting...";
        hint = "Accept the pairing on your phone";
        break;
    case BT_STATE_CONNECTED:
    case BT_STATE_STREAMING:
        snprintf(line, sizeof(line), "%s %s", st == BT_STATE_STREAMING ? "Playing from" : "Connected to",
                 peer[0] ? peer : "phone");
        status = line;
        if (st == BT_STATE_STREAMING && !playing_here()) hint = "Tap play to listen here";
        break;
    case BT_STATE_FAILED:
        status = "Bluetooth failed to start";
        break;
    }
    set_text(status_label, status);
    set_text(hint_label, hint);

    bool connected = st == BT_STATE_CONNECTED || st == BT_STATE_STREAMING;
    set_text(title_label, connected ? title : "");
    set_text(artist_label, connected ? artist : "");
    show(controls, connected);

    /* Scan button and results only while waiting for a phone */
    bool waiting = st == BT_STATE_WAITING;
    show(scan_btn, waiting);
    show(found_list, waiting);
    show(hint_label, !waiting);
    if (waiting) {
        bool busy = bt_scanning();
        set_text(scan_label, busy ? "Scanning..." : LV_SYMBOL_REFRESH "  Scan");
        if (busy) lv_obj_add_state(scan_btn, LV_STATE_DISABLED);
        else lv_obj_remove_state(scan_btn, LV_STATE_DISABLED);
        refresh_list();
    }
    bool pausable = playing_here() || (bt_remote_playing() && !bt_sink_active());
    set_text(toggle_label, pausable ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
}

static void deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != scr_self) return;
    lv_timer_delete(refresh_timer);
    refresh_timer = NULL;
    scr_self = NULL;
}

/* Round transport button with an LVGL symbol */
static lv_obj_t *add_round_button(lv_obj_t *parent, int size, const char *symbol, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, size, size);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    theme_button(b);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, size >= 60 ? &lv_font_montserrat_28 : &lv_font_montserrat_20, 0);
    lv_label_set_text(l, symbol);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    return b;
}

lv_obj_t *ui_bt_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    if (refresh_timer) lv_timer_delete(refresh_timer);   /* previous screen not deleted yet */
    scr_self = scr;
    lv_obj_add_event_cb(scr, deleted_cb, LV_EVENT_DELETE, NULL);

    lv_obj_t *heading = lv_label_create(scr);
    lv_obj_set_style_text_color(heading, THEME_DIM, 0);
    lv_label_set_text(heading, LV_SYMBOL_BLUETOOTH " Bluetooth");
    lv_obj_align(heading, LV_ALIGN_CENTER, 0, -138);

    /* On/off: border-only button like the power mode button in Settings */
    lv_obj_t *power = lv_button_create(scr);
    lv_obj_set_size(power, 170, 38);
    lv_obj_set_style_radius(power, 19, 0);
    theme_button(power);
    power_label = lv_label_create(power);
    lv_obj_center(power_label);
    lv_obj_add_event_cb(power, power_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_align(power, LV_ALIGN_CENTER, 0, -100);

    status_label = lv_label_create(scr);
    lv_obj_set_width(status_label, 260);
    lv_label_set_long_mode(status_label, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(status_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_label, THEME_ACCENT, 0);
    lv_label_set_text(status_label, "");
    lv_obj_align(status_label, LV_ALIGN_CENTER, 0, -62);

    hint_label = lv_label_create(scr);
    lv_obj_set_style_text_color(hint_label, THEME_DIM, 0);
    lv_label_set_text(hint_label, "");
    lv_obj_align(hint_label, LV_ALIGN_CENTER, 0, -40);

    /* Track from the phone: title (two lines at most) and artist */
    title_label = lv_label_create(scr);
    lv_obj_set_size(title_label, 270, 50);
    lv_label_set_long_mode(title_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(title_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(title_label, &lv_font_montserrat_20, 0);
    lv_label_set_text(title_label, "");
    lv_obj_align(title_label, LV_ALIGN_CENTER, 0, 2);

    artist_label = lv_label_create(scr);
    lv_obj_set_width(artist_label, 250);
    lv_label_set_long_mode(artist_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(artist_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(artist_label, THEME_DIM, 0);
    lv_label_set_text(artist_label, "");
    lv_obj_align(artist_label, LV_ALIGN_CENTER, 0, 40);

    /* Transport row, only shown while a phone is connected */
    /* Scan button and the phones found, in place of the hint and track while waiting for a phone */
    scan_btn = lv_button_create(scr);
    lv_obj_set_size(scan_btn, 150, 36);
    lv_obj_set_style_radius(scan_btn, 18, 0);
    theme_button(scan_btn);
    scan_label = lv_label_create(scan_btn);
    lv_label_set_text(scan_label, "");
    lv_obj_center(scan_label);
    lv_obj_add_event_cb(scan_btn, scan_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_align(scan_btn, LV_ALIGN_CENTER, 0, -18);

    /* Scrollable column of phones, below the Scan button; 92 px tall (two rows) so it ends just above
     * the back button */
    found_list = lv_obj_create(scr);
    lv_obj_remove_style_all(found_list);
    lv_obj_set_size(found_list, 240, 92);
    lv_obj_align(found_list, LV_ALIGN_CENTER, 0, 62);
    lv_obj_set_flex_flow(found_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(found_list, 6, 0);
    lv_obj_set_scroll_dir(found_list, LV_DIR_VER);
    shown_n = -1;   /* force a rebuild on the first refresh */

    controls = lv_obj_create(scr);
    lv_obj_remove_style_all(controls);
    lv_obj_set_size(controls, 220, 66);
    lv_obj_align(controls, LV_ALIGN_CENTER, 0, 90);
    lv_obj_set_flex_flow(controls, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(controls, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(controls, LV_OBJ_FLAG_SCROLLABLE);
    add_round_button(controls, 48, LV_SYMBOL_PREV, previous_cb);
    lv_obj_t *toggle = add_round_button(controls, 64, LV_SYMBOL_PLAY, toggle_cb);
    toggle_label = lv_obj_get_child(toggle, 0);
    add_round_button(controls, 48, LV_SYMBOL_NEXT, next_cb);

    ui_nav_add_back_button(scr);
    refresh_timer = lv_timer_create(refresh_cb, REFRESH_MS, NULL);
    refresh_cb(refresh_timer);
    return scr;
}
