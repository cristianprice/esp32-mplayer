/*
 * "Set up from phone" screen (captive-portal Wi-Fi provisioning). See ui_screens.h and portal/portal.h.
 *
 * Creating the screen starts the portal; deleting it (Cancel / Back, or any other navigation) stops it, so
 * the access point never outlives the screen except for the few seconds the portal needs to close itself.
 * All portal calls are non-blocking flag/state accessors, so they are made directly from the LVGL task; a
 * 500 ms LVGL timer polls portal_state() and refreshes the labels.
 */
#include <stdio.h>
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "net.h"
#include "portal.h"

static lv_obj_t *portal_scr;      /* the live screen; an older one being deleted is ignored */
static lv_obj_t *name_label;      /* access point name */
static lv_obj_t *hint_label;      /* how to reach the page */
static lv_obj_t *status_label;    /* progress line */
static lv_obj_t *cancel_label;    /* "Cancel", becomes "Done" once connected */
static lv_timer_t *poll_timer;
static bool started;              /* portal_start() went through for this screen (it may still have failed) */

/* Updates the labels from the portal state; also retries the start while a previous run is closing */
static void poll_cb(lv_timer_t *t)
{
    if (!started) started = portal_start() != ESP_ERR_INVALID_STATE;   /* other errors show as PORTAL_ERROR */
    portal_state_t st = portal_state();

    lv_label_set_text(name_label, portal_ap_name()[0] ? portal_ap_name() : "...");
    const char *ip = portal_ap_ip()[0] ? portal_ap_ip() : "192.168.4.1";
    lv_label_set_text_fmt(hint_label, "The setup page opens by itself.\nIf not, open %s", ip);

    char ssid[33], buf[120];
    portal_target(ssid, sizeof(ssid));
    switch (st) {
    case PORTAL_OFF:
    case PORTAL_STARTING:
        snprintf(buf, sizeof(buf), "Starting...");
        break;
    case PORTAL_WAITING:
        snprintf(buf, sizeof(buf), portal_clients() ? "Phone joined:\nfill in the page" : "Waiting for your phone...");
        break;
    case PORTAL_CONNECTING:
        snprintf(buf, sizeof(buf), "Connecting to\n%s...", ssid);
        break;
    case PORTAL_CONNECTED:
        snprintf(buf, sizeof(buf), "Connected to %s\n%s", ssid, net_ip());
        lv_label_set_text(cancel_label, LV_SYMBOL_OK " Done");
        break;
    case PORTAL_FAILED:
        snprintf(buf, sizeof(buf), "Could not join %s.\nTry again on the phone.", ssid);
        break;
    case PORTAL_TIMEOUT:
        snprintf(buf, sizeof(buf), "Closed: no phone joined\nfor 10 minutes");
        break;
    default:
        snprintf(buf, sizeof(buf), "Could not start\nthe setup network");
        break;
    }
    lv_label_set_text(status_label, buf);
}

/* Screen deleted (Cancel/Done or other navigation): stop the portal and the timer */
static void deleted_cb(lv_event_t *e)
{
    /* A reopened screen is built before the old one is deleted: only the live one stops the portal */
    if (lv_event_get_target(e) != portal_scr) return;
    portal_stop();
    if (poll_timer) lv_timer_delete(poll_timer);
    poll_timer = NULL;
    portal_scr = NULL;
}

/* Centred label of the given width at y from the top */
static lv_obj_t *add_label(lv_obj_t *scr, int width, int y)
{
    lv_obj_t *l = lv_label_create(scr);
    lv_obj_set_width(l, width);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, y);
    return l;
}

lv_obj_t *ui_portal_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_set_scroll_dir(scr, LV_DIR_NONE);   /* fixed layout (lv_obj_remove_flag is deprecated in this LVGL) */
    portal_scr = scr;
    lv_obj_add_event_cb(scr, deleted_cb, LV_EVENT_DELETE, NULL);

    lv_obj_t *title = add_label(scr, 220, 40);
    lv_label_set_text(title, "Set up from phone");
    lv_obj_t *join = add_label(scr, 260, 76);
    lv_obj_set_style_text_color(join, THEME_DIM, 0);
    lv_label_set_text(join, "Join this Wi-Fi on your phone:");

    name_label = add_label(scr, 280, 100);
    lv_obj_set_style_text_font(name_label, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(name_label, THEME_ACCENT, 0);

    hint_label = add_label(scr, 270, 142);
    lv_obj_set_style_text_color(hint_label, THEME_DIM, 0);

    status_label = add_label(scr, 250, 200);
    lv_obj_set_style_text_color(status_label, THEME_ACCENT, 0);

    /* Cancel = the usual back button (to the Wi-Fi list); leaving the screen stops the portal */
    lv_obj_t *back = ui_nav_add_back_button_to(scr, SCREEN_WIFI);
    lv_obj_set_width(back, 110);
    cancel_label = lv_obj_get_child(back, 0);
    lv_label_set_text(cancel_label, LV_SYMBOL_CLOSE " Cancel");

    started = portal_start() != ESP_ERR_INVALID_STATE;
    if (poll_timer) lv_timer_delete(poll_timer);   /* leftover from a screen being reopened */
    poll_timer = lv_timer_create(poll_cb, 500, NULL);
    poll_cb(NULL);
    return scr;
}
