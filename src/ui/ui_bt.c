/* Bluetooth screen (SCREEN_BT): headphones and speakers. See ui_screens.h and bt/bt.h.
 *
 * Top: an on/off button and a status line. While no sink is connected: a Scan button and the headphones and
 * speakers it found (name and signal strength); tapping one connects and pairs. A Forget button next to Scan
 * drops the remembered sink. While connected: Disconnect and Forget. Whatever the player plays goes to the
 * sink while it is connected, so this screen has no transport controls; the knob sets the volume as usual. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "bt.h"

#define REFRESH_MS 300

static lv_obj_t *scr_self;   /* to ignore stale delete events after reopening */
static lv_obj_t *power_label, *status_label, *hint_label;
static lv_obj_t *scan_btn, *scan_label, *found_list, *forget_btn, *connected_row;
static lv_timer_t *refresh_timer;
/* What the list currently shows, so it is rebuilt only when the scan results change */
static bt_found_t shown[BT_MAX_FOUND];
static int shown_n = -1;

static void power_cb(lv_event_t *e)
{
    bt_set_mode(bt_mode() == BT_MODE_OFF ? BT_MODE_ON : BT_MODE_OFF);
}

static void scan_cb(lv_event_t *e)
{
    bt_scan();
}

static void disconnect_cb(lv_event_t *e)
{
    bt_disconnect();
}

static void forget_cb(lv_event_t *e)
{
    bt_forget();
}

/* A sink in the list: the index into shown[] is the user data */
static void sink_cb(lv_event_t *e)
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

/* Rebuilds the sink list if the scan results changed since the last refresh */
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
        if (now[i].rssi) lv_label_set_text_fmt(l, LV_SYMBOL_AUDIO "  %s  %d dBm", text, now[i].rssi);
        else lv_label_set_text_fmt(l, LV_SYMBOL_AUDIO "  %s", text);
        lv_obj_center(l);
        lv_obj_add_event_cb(b, sink_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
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
    char peer[64], saved[64], line[96];
    bt_peer_name(peer, sizeof(peer));
    bt_saved_name(saved, sizeof(saved));
    const char *who = peer[0] ? peer : "headphones";

    set_text(power_label, bt_mode() == BT_MODE_OFF ? "Bluetooth: Off" : "Bluetooth: On");
    const char *status = "", *hint = "";
    switch (st) {
    case BT_STATE_OFF:
        status = "Bluetooth is off";
        hint = "Turn it on to play on headphones";
        break;
    case BT_STATE_STARTING:
        status = bt_mode() == BT_MODE_OFF ? "Switching off..." : "Starting...";
        break;
    case BT_STATE_WAITING:
        if (bt_scanning()) status = "Searching...";
        else if (bt_connect_failed()) status = "Could not connect";
        else status = "Not connected";
        break;
    case BT_STATE_CONNECTING:
        snprintf(line, sizeof(line), "%s %s...", bt_reconnecting() ? "Reconnecting to" : "Connecting to", who);
        status = line;
        hint = "Pairing mode on the headphones";
        break;
    case BT_STATE_CONNECTED:
        snprintf(line, sizeof(line), "Connected to %s", who);
        status = line;
        hint = "Starting the audio stream...";
        break;
    case BT_STATE_STREAMING:
        snprintf(line, sizeof(line), "Playing on %s", who);
        status = line;
        hint = bt_volume_absolute() ? "The knob sets the headphone volume" : "The knob sets the volume";
        break;
    case BT_STATE_FAILED:
        status = "Bluetooth failed to start";
        break;
    }
    set_text(status_label, status);
    set_text(hint_label, hint);

    /* Scan button and results while no sink is connected (also during our own reconnect attempts, so another
     * sink can be picked; the connect then follows the attempt) */
    bool waiting = st == BT_STATE_WAITING || (st == BT_STATE_CONNECTING && bt_reconnecting());
    bool connected = st == BT_STATE_CONNECTED || st == BT_STATE_STREAMING;
    show(scan_btn, waiting);
    show(found_list, waiting);
    show(forget_btn, waiting && saved[0]);
    show(hint_label, !waiting);
    show(connected_row, connected);
    if (waiting) {
        bool busy = bt_scanning();
        set_text(scan_label, busy ? "Scanning..." : LV_SYMBOL_REFRESH "  Scan");
        if (busy || st != BT_STATE_WAITING) lv_obj_add_state(scan_btn, LV_STATE_DISABLED);
        else lv_obj_remove_state(scan_btn, LV_STATE_DISABLED);
        refresh_list();
    }
}

static void deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != scr_self) return;
    lv_timer_delete(refresh_timer);
    refresh_timer = NULL;
    scr_self = NULL;
}

/* Border-only pill button with a text label */
static lv_obj_t *add_button(lv_obj_t *parent, int w, const char *text, lv_event_cb_t cb, lv_obj_t **label)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, w, 36);
    lv_obj_set_style_radius(b, 18, 0);
    theme_button(b);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    if (label) *label = l;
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
    lv_label_set_text(heading, LV_SYMBOL_BLUETOOTH " Headphones");
    lv_obj_align(heading, LV_ALIGN_CENTER, 0, -138);

    /* On/off: border-only button like the power mode button in Settings */
    lv_obj_t *power = lv_button_create(scr);
    lv_obj_set_size(power, 180, 38);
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
    lv_obj_set_width(hint_label, 270);
    lv_label_set_long_mode(hint_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(hint_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(hint_label, THEME_DIM, 0);
    lv_label_set_text(hint_label, "");
    lv_obj_align(hint_label, LV_ALIGN_CENTER, 0, -36);

    /* Scan (and Forget, when a sink is remembered), in place of the hint while no sink is connected */
    scan_btn = add_button(scr, 130, "", scan_cb, &scan_label);
    lv_obj_align(scan_btn, LV_ALIGN_CENTER, -70, -18);
    forget_btn = add_button(scr, 110, LV_SYMBOL_TRASH " Forget", forget_cb, NULL);
    lv_obj_align(forget_btn, LV_ALIGN_CENTER, 66, -18);

    /* Scrollable column of sinks below the buttons; 92 px tall (two rows) so it ends just above the back
     * button */
    found_list = lv_obj_create(scr);
    lv_obj_remove_style_all(found_list);
    lv_obj_set_size(found_list, 250, 92);
    lv_obj_align(found_list, LV_ALIGN_CENTER, 0, 62);
    lv_obj_set_flex_flow(found_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(found_list, 6, 0);
    lv_obj_set_scroll_dir(found_list, LV_DIR_VER);
    shown_n = -1;   /* force a rebuild on the first refresh */

    /* Disconnect / Forget while a sink is connected */
    connected_row = lv_obj_create(scr);
    lv_obj_remove_style_all(connected_row);
    lv_obj_set_size(connected_row, 260, 44);
    lv_obj_align(connected_row, LV_ALIGN_CENTER, 0, 20);
    lv_obj_set_flex_flow(connected_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(connected_row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(connected_row, LV_OBJ_FLAG_SCROLLABLE);
    add_button(connected_row, 125, LV_SYMBOL_CLOSE " Disconnect", disconnect_cb, NULL);
    add_button(connected_row, 110, LV_SYMBOL_TRASH " Forget", forget_cb, NULL);

    ui_nav_add_back_button(scr);
    refresh_timer = lv_timer_create(refresh_cb, REFRESH_MS, NULL);
    refresh_cb(refresh_timer);
    return scr;
}
