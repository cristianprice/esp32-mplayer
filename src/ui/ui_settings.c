/* Settings screen: brightness (arc around the rim), power mode, USB sound card on/off (and the way to the USB
 * audio screen), screen-off timeout (roller) and SD card space.
 * See ui_screens.h.
 *
 * Layout: inside the arc the items form one vertical stack. Only the top caption has a fixed position; every
 * other item is aligned below the previous one, so a change in one item's height (e.g. the roller) moves the
 * rest down instead of overlapping. The stack must end above the back button (bottom edge, 48 px tall). */
#include <stdio.h>
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "display.h"
#include "settings.h"
#include "idle.h"
#include "sdcard.h"
#include "power.h"
#include "usb_audio.h"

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

/* Mode name for the power pill: "Power: Performance" is 146 px of text in a 150 px pill, so that one is shortened */
static const char *pill_mode_name(power_mode_t m)
{
    return m == POWER_PERFORMANCE ? "Perf" : power_mode_name(m);
}

/* Power button tapped: step to the next mode (Auto -> Saver -> Performance -> Auto). power_set_mode() applies it
 * at once and saves it. */
static void power_cb(lv_event_t *e)
{
    power_mode_t m = (power_mode() + 1) % POWER_MODE_COUNT;
    power_set_mode(m);
    lv_label_set_text_fmt(lv_event_get_user_data(e), "Power: %s", pill_mode_name(m));
}

/* "USB: On/Off" part of the USB pill tapped: switch the USB sound card on or off (saved). On, the PC sees a
 * speaker on the USB-OTG side of the cable (notch up); it costs some power, as the USB PHY stays on and light
 * sleep is blocked. */
static void usb_cb(lv_event_t *e)
{
    bool on = !usb_audio_enabled();
    if (usb_audio_set_enabled(on) != ESP_OK) on = usb_audio_enabled();
    lv_label_set_text(lv_event_get_user_data(e), on ? "USB: On" : "USB: Off");
}

/* Chevron part of the USB pill tapped: open the USB audio screen; its Back button comes back here */
static void usb_open_cb(lv_event_t *e)
{
    ui_usbaudio_open(SCREEN_SETTINGS);
}

/* One part of the USB pill: a borderless button (the pill draws the outline), 28 px tall to fit inside it */
static lv_obj_t *usb_part(lv_obj_t *parent, int32_t width, const char *text, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, width, 28);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    theme_button(b);
    lv_obj_set_style_border_width(b, 0, 0);
    lv_obj_set_style_border_width(b, 0, LV_STATE_FOCUSED);
    lv_obj_set_style_border_width(b, 0, LV_STATE_PRESSED);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, l);
    return b;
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
    lv_obj_align(cap, LV_ALIGN_CENTER, 0, -126);   /* top of the stack, just inside the arc */

    bright_label = lv_label_create(scr);
    lv_obj_set_style_text_color(bright_label, THEME_ACCENT, 0);
    lv_obj_set_style_text_font(bright_label, &lv_font_montserrat_28, 0);
    lv_label_set_text_fmt(bright_label, "%d%%", st->brightness);
    lv_obj_align_to(bright_label, cap, LV_ALIGN_OUT_BOTTOM_MID, 0, 0);

    /* Power mode: tap to cycle. The knob has no push button, so this is a touch-only control. */
    lv_obj_t *pwr = lv_button_create(scr);
    lv_obj_set_size(pwr, 150, 32);
    lv_obj_set_style_radius(pwr, LV_RADIUS_CIRCLE, 0);
    theme_button(pwr);
    lv_obj_t *pwr_label = lv_label_create(pwr);
    lv_label_set_text_fmt(pwr_label, "Power: %s", pill_mode_name(power_mode()));
    lv_obj_center(pwr_label);
    lv_obj_add_event_cb(pwr, power_cb, LV_EVENT_CLICKED, pwr_label);
    /* Power and USB share one row, centred together: 150 + 4 + 98 = 252 px, so Power sits 51 px left of centre.
     * 252 px is the most this row can take: its end caps reach r 145 and the brightness knob reaches in to
     * about r 147 (arc inner edge r 152, knob radius ~14 around r 161). */
    lv_obj_align_to(pwr, bright_label, LV_ALIGN_OUT_BOTTOM_MID, -51, 4);

    /* USB pill, split in two (touch-only, like Power). Inside its 2 px outline (94 px of content): the left
     * 67 px "USB: On/Off" toggles the USB sound card (usb_audio.h), a 1 px divider, then the right 26 px
     * chevron opens the USB audio screen. "USB: Off" is 59 px of text, 4 px clear on each side.
     * The chevron is a child of the screen, not of the pill, so its touch area can reach 8 px past it on
     * every side (LVGL only hit-tests children inside their parent's box): about 42 x 44 px to aim at, taken
     * from the toggle's right edge and from the arc behind it. */
    lv_obj_t *usb = lv_obj_create(scr);
    lv_obj_remove_style_all(usb);
    lv_obj_set_size(usb, 98, 32);
    lv_obj_set_style_radius(usb, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(usb, 2, 0);
    lv_obj_set_style_border_color(usb, THEME_DIM, 0);
    lv_obj_set_scrollable(usb, false);
    lv_obj_set_clickable(usb, false);   /* only the two parts react */
    lv_obj_align_to(usb, pwr, LV_ALIGN_OUT_RIGHT_MID, 4, 0);
    lv_obj_t *usb_toggle = usb_part(usb, 67, usb_audio_enabled() ? "USB: On" : "USB: Off", usb_cb);
    lv_obj_align(usb_toggle, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *usb_open = usb_part(scr, 26, LV_SYMBOL_RIGHT, usb_open_cb);
    lv_obj_align_to(usb_open, usb, LV_ALIGN_RIGHT_MID, -2, 0);   /* inside the right end of the outline */
    lv_obj_set_ext_click_area(usb_open, 8);
    lv_obj_t *divider = lv_obj_create(usb);
    lv_obj_remove_style_all(divider);
    lv_obj_set_size(divider, 1, 16);
    lv_obj_set_style_bg_color(divider, THEME_DIM, 0);
    lv_obj_set_style_bg_opa(divider, LV_OPA_COVER, 0);
    lv_obj_set_clickable(divider, false);
    lv_obj_align(divider, LV_ALIGN_LEFT_MID, 67, 0);

    lv_obj_t *cap2 = lv_label_create(scr);
    lv_obj_set_style_text_color(cap2, THEME_DIM, 0);
    lv_label_set_text(cap2, "Screen off after");
    lv_obj_align_to(cap2, pwr, LV_ALIGN_OUT_BOTTOM_MID, 51, 8);   /* back to the centre line */

    /* Roller inside the arc. Tap it to give it the knob focus. */
    lv_obj_t *roller = lv_roller_create(scr);
    lv_roller_set_options(roller, "15 s\n30 s\n1 min\n5 min\nNever", LV_ROLLER_MODE_NORMAL);
    lv_roller_set_visible_row_count(roller, 3);
    lv_obj_set_width(roller, 120);
    lv_obj_set_style_text_line_space(roller, 6, 0);   /* tighter rows: the 3-row roller must fit above the SD line */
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
    lv_obj_align_to(roller, cap2, LV_ALIGN_OUT_BOTTOM_MID, 0, 4);   /* after setting rows/spacing: height is final */
    lv_obj_add_event_cb(roller, timeout_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_group_add_obj(g, roller);

    /* SD card free space, between the roller and the back button. Measured once, when the screen opens. */
    char sd[48];
    format_sd_space(sd, sizeof(sd));
    lv_obj_t *sd_label = lv_label_create(scr);
    lv_obj_set_style_text_color(sd_label, THEME_DIM, 0);
    lv_label_set_text(sd_label, sd);
    lv_obj_align_to(sd_label, roller, LV_ALIGN_OUT_BOTTOM_MID, 0, 6);

    ui_nav_add_back_button(scr);
    return scr;
}
