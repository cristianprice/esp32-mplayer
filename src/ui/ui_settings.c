/* Settings screen: brightness (arc around the rim) and screen-off timeout (roller). See ui_screens.h. */
#include <stdio.h>
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "display.h"
#include "settings.h"
#include "idle.h"
#include "sdcard.h"

/* Roller entries and the matching timeout values in seconds (0 = never). Order must match the roller text. */
static const uint16_t timeouts[] = {15, 30, 60, 300, 0};

static lv_obj_t *bright_label;   /* "NN%" text under the arc caption */

/* Arc moved: update the label and change the real backlight immediately for live feedback.
 * Not saved yet - see brightness_done_cb. */
static void brightness_cb(lv_event_t *e)
{
    int v = lv_arc_get_value(lv_event_get_target(e));
    lv_label_set_text_fmt(bright_label, "%d%%", v);
    backlight_set(v);
}

/* Save to flash only when the finger is released or the arc loses focus, not on every step,
 * to avoid wearing out flash while dragging. */
static void brightness_done_cb(lv_event_t *e)
{
    settings_set_brightness(lv_arc_get_value(lv_event_get_target(e)));
}

/* Roller changed: store the matching timeout and restart the idle timer */
static void timeout_cb(lv_event_t *e)
{
    uint16_t idx = lv_roller_get_selected(lv_event_get_target(e));
    settings_set_screen_timeout(timeouts[idx]);
    idle_settings_changed();
}

/* Builds the "SD: 1.2 GB free of 3.7 GB" line; shows "No SD card" if the card is not mounted.
 * Uses MB below 1 GB so small cards still read sensibly. */
static void format_sd_space(char *out, size_t n)
{
    uint64_t total, free_b;
    if (sdcard_get_space(&total, &free_b) != ESP_OK) {
        snprintf(out, n, "No SD card");
    } else if (total >= (1ULL << 30)) {
        snprintf(out, n, "SD: %.1f GB free of %.1f GB", free_b / 1073741824.0, total / 1073741824.0);
    } else {
        snprintf(out, n, "SD: %u MB free of %u MB", (unsigned)(free_b >> 20), (unsigned)(total >> 20));
    }
}

lv_obj_t *ui_settings_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_group_t *g = lv_group_get_default();
    const settings_t *st = settings_get();

    /* Brightness: a 270-degree arc hugging the round edge. Rotation 135 puts the gap at the bottom. */
    lv_obj_t *arc = lv_arc_create(scr);
    lv_obj_set_size(arc, 340, 340);
    lv_obj_center(arc);
    lv_arc_set_rotation(arc, 135);
    lv_arc_set_bg_angles(arc, 0, 270);
    lv_arc_set_range(arc, 5, 100);   /* never fully dark: the user could not see the screen to undo it */
    lv_arc_set_value(arc, st->brightness);
    lv_obj_set_style_arc_width(arc, 18, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 18, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, THEME_DIM, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, THEME_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(arc, THEME_ACCENT, LV_PART_KNOB);
    lv_obj_add_event_cb(arc, brightness_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(arc, brightness_done_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(arc, brightness_done_cb, LV_EVENT_DEFOCUSED, NULL);
    lv_group_add_obj(g, arc);   /* first object in the group: starts focused, knob edits it */

    lv_obj_t *cap = lv_label_create(scr);
    lv_obj_set_style_text_color(cap, THEME_DIM, 0);
    lv_label_set_text(cap, "Brightness");
    lv_obj_align(cap, LV_ALIGN_CENTER, 0, -86);

    bright_label = lv_label_create(scr);
    lv_obj_set_style_text_color(bright_label, THEME_ACCENT, 0);
    lv_obj_set_style_text_font(bright_label, &lv_font_montserrat_28, 0);
    lv_label_set_text_fmt(bright_label, "%d%%", st->brightness);
    lv_obj_align(bright_label, LV_ALIGN_CENTER, 0, -56);

    lv_obj_t *cap2 = lv_label_create(scr);
    lv_obj_set_style_text_color(cap2, THEME_DIM, 0);
    lv_label_set_text(cap2, "Screen off after");
    lv_obj_align(cap2, LV_ALIGN_CENTER, 0, -12);

    /* Roller inside the arc. Tap it to give it the knob focus. */
    lv_obj_t *roller = lv_roller_create(scr);
    lv_roller_set_options(roller, "15 s\n30 s\n1 min\n5 min\nNever", LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(roller, 3);
    lv_obj_set_width(roller, 120);
    lv_obj_align(roller, LV_ALIGN_CENTER, 0, 48);
    /* Border-only roller: black fill, orange border, selected row in orange */
    lv_obj_set_style_bg_color(roller, THEME_BG, 0);
    lv_obj_set_style_border_width(roller, 2, 0);
    lv_obj_set_style_border_color(roller, THEME_DIM, 0);
    lv_obj_set_style_border_color(roller, THEME_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_outline_width(roller, 0, LV_STATE_FOCUSED);
    lv_obj_set_style_text_color(roller, THEME_DIM, 0);
    lv_obj_set_style_text_color(roller, THEME_ACCENT, LV_PART_SELECTED);
    lv_obj_set_style_bg_opa(roller, LV_OPA_TRANSP, LV_PART_SELECTED);
    /* Preselect the saved value; fall back to 1 min if the stored value is not in the list */
    uint16_t sel = 2;
    for (unsigned i = 0; i < sizeof(timeouts) / sizeof(timeouts[0]); i++)
        if (timeouts[i] == st->screen_timeout_s) sel = i;
    lv_roller_set_selected(roller, sel, LV_ANIM_OFF);
    lv_obj_add_event_cb(roller, timeout_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_group_add_obj(g, roller);

    /* SD card free space, between the roller and the back button. Measured once, when the screen opens. */
    char sd[48];
    format_sd_space(sd, sizeof(sd));
    lv_obj_t *sd_label = lv_label_create(scr);
    lv_obj_set_style_text_color(sd_label, THEME_DIM, 0);
    lv_label_set_text(sd_label, sd);
    lv_obj_align(sd_label, LV_ALIGN_CENTER, 0, 100);

    ui_nav_add_back_button(scr);
    return scr;
}
