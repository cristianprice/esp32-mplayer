/* FTP screen: switch the FTP server on or off and show how to reach it. See ui_screens.h.
 * The switch shows the SAVED choice (ftp_enabled), which survives reboots; the label below shows what the
 * server is actually doing, since it only runs while Wi-Fi is connected. */
#include <stdio.h>
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "ftp_server.h"
#include "net.h"

static lv_obj_t *addr_label;       /* "ftp://192.168.x.x" or a hint why it is unavailable */
static lv_timer_t *refresh_timer;
static lv_obj_t *ftp_scr;          /* screen that owns the two objects above */

/* Updates the address / status text from the current server and network state */
static void refresh(void)
{
    const char *ip = net_ip();
    if (!ftp_enabled()) lv_label_set_text(addr_label, "Off");
    else if (!ip[0]) lv_label_set_text(addr_label, "Starts when Wi-Fi connects");
    else if (ftp_running()) lv_label_set_text_fmt(addr_label, "ftp://%s", ip);
    else lv_label_set_text(addr_label, "Starting...");
}

static void refresh_cb(lv_timer_t *t)
{
    refresh();
}

/* Switch toggled: save the choice; the server follows it (now, or once Wi-Fi connects) */
static void switch_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    ftp_set_enabled(lv_obj_has_state(sw, LV_STATE_CHECKED));
    refresh();
}

/* Screen deleted: forget the widgets, stop the refresh timer. The server keeps running in the background
 * so transfers continue after leaving the screen. */
static void deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != ftp_scr) return;   /* ignore a stale screen deleted after reopening */
    if (refresh_timer) lv_timer_delete(refresh_timer);
    refresh_timer = NULL;
    addr_label = NULL;
}

lv_obj_t *ui_ftp_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    ftp_scr = scr;
    lv_obj_add_event_cb(scr, deleted_cb, LV_EVENT_DELETE, NULL);

    lv_obj_t *title = lv_label_create(scr);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(title, THEME_ACCENT, 0);
    lv_label_set_text(title, "FTP");
    lv_obj_align(title, LV_ALIGN_CENTER, 0, -90);

    /* Orange-on-black switch; starts in the saved state */
    lv_obj_t *sw = lv_switch_create(scr);
    lv_obj_set_size(sw, 90, 46);
    lv_obj_align(sw, LV_ALIGN_CENTER, 0, -36);
    lv_obj_set_style_bg_color(sw, THEME_BG, 0);
    lv_obj_set_style_border_width(sw, 2, 0);
    lv_obj_set_style_border_color(sw, THEME_ACCENT, 0);
    lv_obj_set_style_bg_color(sw, THEME_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(sw, THEME_ACCENT, LV_PART_KNOB);
    lv_obj_set_style_outline_width(sw, 0, LV_STATE_FOCUSED);
    lv_obj_set_style_border_width(sw, 4, LV_STATE_FOCUSED);
    if (ftp_enabled()) lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, switch_cb, LV_EVENT_VALUE_CHANGED, NULL);

    addr_label = lv_label_create(scr);
    lv_obj_set_width(addr_label, 240);
    lv_obj_set_style_text_align(addr_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(addr_label, LV_LABEL_LONG_DOT);
    lv_obj_align(addr_label, LV_ALIGN_CENTER, 0, 20);

    /* Anonymous read/write access is a deliberate choice, so tell the user clearly */
    lv_obj_t *warn = lv_label_create(scr);
    lv_obj_set_width(warn, 220);
    lv_obj_set_style_text_align(warn, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(warn, THEME_DIM, 0);
    lv_label_set_text(warn, "No password: anyone on your network can read and write the SD card");
    lv_obj_align(warn, LV_ALIGN_CENTER, 0, 78);

    refresh();
    if (refresh_timer) lv_timer_delete(refresh_timer);   /* leftover when the screen is reopened */
    refresh_timer = lv_timer_create(refresh_cb, 1000, NULL);   /* the server starts/stops with Wi-Fi in the background */

    ui_nav_add_back_button(scr);
    return scr;
}
