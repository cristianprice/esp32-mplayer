/* Clock screen: large digital time, date, and a seconds arc around the rim. See ui_screens.h. */
#include <time.h>
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "clock.h"

static lv_obj_t *time_label, *date_label, *sec_arc;
static lv_timer_t *tick_timer;
static lv_obj_t *clock_scr;   /* screen owning the widgets above */

/* Refreshes all widgets from the system time (called every 500 ms) */
static void tick_cb(lv_timer_t *t)
{
    if (!clock_valid()) {
        lv_label_set_text(time_label, "--:--");
        lv_label_set_text(date_label, "Waiting for Wi-Fi time");
        lv_arc_set_value(sec_arc, 0);
        return;
    }
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    static const char *days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                   "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    lv_label_set_text_fmt(time_label, "%02d:%02d", tm.tm_hour, tm.tm_min);
    lv_label_set_text_fmt(date_label, "%s %d %s", days[tm.tm_wday], tm.tm_mday, months[tm.tm_mon]);
    lv_arc_set_value(sec_arc, tm.tm_sec);
}

static void deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != clock_scr) return;   /* stale screen deleted after reopening */
    if (tick_timer) lv_timer_delete(tick_timer);
    tick_timer = NULL;
    time_label = date_label = sec_arc = NULL;
}

lv_obj_t *ui_clock_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    clock_scr = scr;
    lv_obj_add_event_cb(scr, deleted_cb, LV_EVENT_DELETE, NULL);

    /* Seconds arc: a full circle that fills clockwise, 0..59 */
    sec_arc = lv_arc_create(scr);
    lv_obj_set_size(sec_arc, 350, 350);
    lv_obj_center(sec_arc);
    lv_arc_set_rotation(sec_arc, 270);          /* start at 12 o'clock */
    lv_arc_set_bg_angles(sec_arc, 0, 360);
    lv_arc_set_range(sec_arc, 0, 59);
    lv_obj_remove_style(sec_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(sec_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(sec_arc, 8, LV_PART_MAIN);
    lv_obj_set_style_arc_width(sec_arc, 8, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(sec_arc, THEME_DIM, LV_PART_MAIN);
    lv_obj_set_style_arc_color(sec_arc, THEME_ACCENT, LV_PART_INDICATOR);

    time_label = lv_label_create(scr);
    lv_obj_set_style_text_font(time_label, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(time_label, THEME_ACCENT, 0);
    lv_obj_align(time_label, LV_ALIGN_CENTER, 0, -20);

    date_label = lv_label_create(scr);
    lv_obj_set_style_text_font(date_label, &lv_font_montserrat_20, 0);
    lv_obj_align(date_label, LV_ALIGN_CENTER, 0, 36);

    ui_nav_add_back_button(scr);
    tick_timer = lv_timer_create(tick_cb, 500, NULL);
    tick_cb(NULL);
    return scr;
}
