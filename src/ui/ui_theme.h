#pragma once
/*
 * Visual theme: orange on black. Buttons are "ghost" buttons: transparent fill with an orange border.
 * All screens use these definitions so the look can be changed in one place.
 */
#include "lvgl.h"

#define THEME_BG      lv_color_black()
#define THEME_ACCENT  lv_color_hex(0xFF8C00)   /* main orange: borders, icons, indicators */
#define THEME_TEXT    lv_color_hex(0xFFA733)   /* light orange for text */
#define THEME_DIM     lv_color_hex(0x7A4400)   /* dark orange for secondary text and inactive tracks */

/* Styles a button as border-only: no fill, orange outline. The selected button (focused with the knob, or
 * pressed by touch) is filled solid orange with a black icon. */
static inline void theme_button(lv_obj_t *b)
{
    lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_border_width(b, 2, 0);
    lv_obj_set_style_border_color(b, THEME_DIM, 0);
    lv_obj_set_style_border_color(b, THEME_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_border_color(b, THEME_ACCENT, LV_STATE_PRESSED);
    /* Selected: solid orange fill, black icon/text */
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_FOCUSED);
    lv_obj_set_style_bg_color(b, THEME_ACCENT, LV_STATE_FOCUSED);
    lv_obj_set_style_text_color(b, THEME_BG, LV_STATE_FOCUSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(b, THEME_ACCENT, LV_STATE_PRESSED);
    lv_obj_set_style_text_color(b, THEME_BG, LV_STATE_PRESSED);
    lv_obj_set_style_outline_width(b, 0, LV_STATE_FOCUSED);   /* no default focus ring */
    lv_obj_set_style_outline_width(b, 0, LV_STATE_FOCUS_KEY);
    lv_obj_set_style_text_color(b, THEME_ACCENT, 0);
}

/* Black screen background with default orange text */
static inline void theme_screen(lv_obj_t *scr)
{
    lv_obj_set_style_bg_color(scr, THEME_BG, 0);
    lv_obj_set_style_text_color(scr, THEME_TEXT, 0);
}
