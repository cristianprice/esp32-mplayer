/* Wi-Fi screens: network list (with the "Set up from phone" entry) and password entry. See ui_screens.h. */
#include <stdio.h>
#include <string.h>
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "net.h"

#define MAX_APS 16

/* ---- State shared between the list screen, its scan task and the password screen ---- */
static net_ap_t aps[MAX_APS];      /* last scan result */
static int ap_count;
static char chosen_ssid[33];       /* network picked by the user, used by the password screen */
static volatile bool scanning;     /* a scan task is running (only one at a time) */

/* Widgets of the list screen. Set to NULL when the screen is deleted so the scan task never touches
 * freed objects (the task checks them while holding the LVGL lock). */
static lv_obj_t *list;
static lv_obj_t *status_label;
static lv_timer_t *status_timer;
static lv_obj_t *wifi_scr;   /* the screen object owning the widgets above */

/* ---------------- list screen ---------------- */

static void rescan_cb(lv_event_t *e);

/* Applies the shared look to a list entry (border-only button) */
static void style_item(lv_obj_t *btn)
{
    theme_button(btn);
    lv_obj_set_style_radius(btn, 12, 0);
}

/* Tap on a network: open the password page, or connect straight away if it is open */
static void network_cb(lv_event_t *e)
{
    int idx = (int)(uintptr_t)lv_event_get_user_data(e);
    strlcpy(chosen_ssid, aps[idx].ssid, sizeof(chosen_ssid));
    if (aps[idx].secure) {
        ui_nav_open(SCREEN_WIFI_PASS);
    } else {
        net_connect(chosen_ssid, "");
        lv_label_set_text(status_label, net_status_text());
    }
}

/* "Set up from phone": open the captive-portal screen */
static void phone_setup_cb(lv_event_t *e)
{
    ui_nav_open(SCREEN_PORTAL);
}

/* Adds one styled, focusable entry to the list (the only lv_list_add_button call: it is deprecated) */
static lv_obj_t *add_item(const char *symbol, const char *text, lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *b = lv_list_add_button(list, symbol, text);
    style_item(b);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user_data);
    lv_group_add_obj(lv_group_get_default(), b);
    return b;
}

/* Fills the list from aps[]. Caller holds the LVGL lock and has checked that 'list' exists. */
static void populate(void)
{
    lv_obj_clean(list);
    add_item(LV_SYMBOL_REFRESH, "Rescan", rescan_cb, NULL);
    /* Captive portal: the phone joins the device's own network and types the password there */
    add_item(LV_SYMBOL_UPLOAD, "Set up from phone", phone_setup_cb, NULL);
    for (int i = 0; i < ap_count; i++) {
        /* lock symbol marks networks that need a password */
        add_item(aps[i].secure ? LV_SYMBOL_EYE_CLOSE : LV_SYMBOL_WIFI, aps[i].ssid, network_cb, (void *)(uintptr_t)i);
    }
    lv_group_focus_obj(lv_obj_get_child(list, 0));
}

/* Background task: scanning blocks for seconds, so it must not run in the LVGL task */
static void scan_task(void *arg)
{
    static net_ap_t found[MAX_APS];
    int n = net_scan(found, MAX_APS);
    lvgl_port_lock(0);
    if (list) {   /* the user may have left the screen meanwhile */
        memcpy(aps, found, sizeof(aps));
        ap_count = n;
        populate();
    }
    lvgl_port_unlock();
    scanning = false;
    vTaskDelete(NULL);
}

/* Starts a scan and shows a "Scanning..." line in the list while it runs */
static void start_scan(void)
{
    if (scanning) return;
    scanning = true;
    lv_obj_clean(list);
    lv_obj_t *t = lv_list_add_text(list, "Scanning...");
    lv_obj_set_style_text_color(t, THEME_DIM, 0);
    xTaskCreate(scan_task, "wifi_scan", 4096, NULL, 4, NULL);
}

static void rescan_cb(lv_event_t *e)
{
    start_scan();
}

/* Refreshes the status line once a second (connecting -> connected) */
static void status_timer_cb(lv_timer_t *t)
{
    char buf[80];
    const char *ip = net_ip();
    snprintf(buf, sizeof(buf), "%s%s%s", net_status_text(), ip[0] ? "\n" : "", ip);
    lv_label_set_text(status_label, buf);
}

/* Screen deleted: forget the widgets and stop the timer */
static void list_screen_deleted_cb(lv_event_t *e)
{
    /* When the screen is reopened, the new one is built before the old one is deleted: ignore the old one */
    if (lv_event_get_target(e) != wifi_scr) return;
    list = NULL;
    status_label = NULL;
    if (status_timer) lv_timer_delete(status_timer);
    status_timer = NULL;
}

lv_obj_t *ui_wifi_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    wifi_scr = scr;
    lv_obj_add_event_cb(scr, list_screen_deleted_cb, LV_EVENT_DELETE, NULL);

    /* Connection status near the top, where the round screen is still wide enough */
    status_label = lv_label_create(scr);
    lv_obj_set_width(status_label, 230);
    lv_obj_set_style_text_align(status_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(status_label, LV_LABEL_LONG_DOT);
    lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, 36);
    status_timer_cb(NULL);
    if (status_timer) lv_timer_delete(status_timer);   /* leftover from a screen being reopened */
    status_timer = lv_timer_create(status_timer_cb, 1000, NULL);

    /* Scrollable list of networks inside the safe area of the circle */
    list = lv_list_create(scr);
    lv_obj_set_size(list, 250, 190);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 80);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_row(list, 6, 0);

    ui_nav_add_back_button(scr);
    start_scan();
    return scr;
}

/* ---------------- password screen ---------------- */

static lv_obj_t *pass_ta;   /* text box showing what has been typed */

/* Keyboard "ok" -> connect and go back to the list; "close" -> just go back */
static void keyboard_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) == LV_EVENT_READY) net_connect(chosen_ssid, lv_textarea_get_text(pass_ta));
    ui_nav_open(SCREEN_WIFI);
}

lv_obj_t *ui_wifi_pass_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *cap = lv_label_create(scr);
    lv_obj_set_width(cap, 220);
    lv_obj_set_style_text_align(cap, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(cap, LV_LABEL_LONG_DOT);
    lv_label_set_text_fmt(cap, "Password: %s", chosen_ssid);
    lv_obj_align(cap, LV_ALIGN_TOP_MID, 0, 36);

    /* One-line text box with orange border */
    pass_ta = lv_textarea_create(scr);
    lv_textarea_set_one_line(pass_ta, true);
    lv_textarea_set_max_length(pass_ta, 63);   /* longest WPA passphrase */
    lv_obj_set_size(pass_ta, 240, 40);
    lv_obj_align(pass_ta, LV_ALIGN_TOP_MID, 0, 62);
    lv_obj_set_style_bg_color(pass_ta, THEME_BG, 0);
    lv_obj_set_style_border_color(pass_ta, THEME_ACCENT, 0);
    lv_obj_set_style_border_width(pass_ta, 2, 0);
    lv_obj_set_style_text_color(pass_ta, THEME_ACCENT, 0);

    /* On-screen keyboard (touch only: the knob has no push button to press a key) */
    lv_obj_t *kb = lv_keyboard_create(scr);
    lv_obj_set_size(kb, 280, 140);
    lv_obj_align(kb, LV_ALIGN_TOP_MID, 0, 112);
    lv_keyboard_set_textarea(kb, pass_ta);
    lv_obj_set_style_bg_opa(kb, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(kb, 0, 0);
    lv_obj_set_style_pad_all(kb, 0, 0);
    lv_obj_set_style_bg_opa(kb, LV_OPA_TRANSP, LV_PART_ITEMS);
    lv_obj_set_style_border_width(kb, 1, LV_PART_ITEMS);
    lv_obj_set_style_border_color(kb, THEME_DIM, LV_PART_ITEMS);
    lv_obj_set_style_text_color(kb, THEME_ACCENT, LV_PART_ITEMS);
    lv_obj_set_style_shadow_width(kb, 0, LV_PART_ITEMS);
    /* Pressed / toggled keys fill orange with black text, like selected buttons elsewhere */
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(kb, THEME_ACCENT, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(kb, THEME_BG, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(kb, THEME_ACCENT, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(kb, THEME_BG, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_add_event_cb(kb, keyboard_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(kb, keyboard_cb, LV_EVENT_CANCEL, NULL);

    ui_nav_add_back_button(scr);
    return scr;
}
