/* Radial home menu. See ui_screens.h. */
#include <math.h>
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"

#define MENU_RADIUS 116   /* distance from screen centre to each button centre, px */
#define MENU_BTN    62    /* button diameter, px; 10 buttons fit the ring (73 px apart), and 116 + 31 = 147 px stays inside the 180 px screen radius */

/* Menu entries in clockwise order starting at the top */
static const struct {
    const char *symbol;   /* LVGL built-in icon glyph */
    const char *name;     /* caption shown in the centre while the item is highlighted */
    screen_id_t id;
} items[] = {
    {LV_SYMBOL_AUDIO, "Library", SCREEN_LIBRARY},
    {LV_SYMBOL_VOLUME_MAX, "Radio", SCREEN_RADIO},   /* not the Wi-Fi glyph: that one belongs to the Wi-Fi entry */
    {LV_SYMBOL_VIDEO, "Video", SCREEN_VIDEO},
    {LV_SYMBOL_IMAGE, "Photos", SCREEN_PHOTOS},
    {LV_SYMBOL_BELL, "Clock", SCREEN_CLOCK},
    {LV_SYMBOL_REFRESH, "Timer", SCREEN_TIMER},   /* LVGL has no hourglass glyph; the circular arrow stands in */
    {LV_SYMBOL_WIFI, "Wi-Fi", SCREEN_WIFI},
    {LV_SYMBOL_UPLOAD, "FTP", SCREEN_FTP},
    {LV_SYMBOL_BLUETOOTH, "Bluetooth", SCREEN_BT},
    {LV_SYMBOL_SETTINGS, "Settings", SCREEN_SETTINGS},
};
#define N_ITEMS (sizeof(items) / sizeof(items[0]))

static lv_obj_t *title;           /* centre caption */
static lv_obj_t *btns[N_ITEMS];   /* the menu buttons, same order as items[] */

/* Shows the name of the highlighted item in the centre */
static void update_title(lv_obj_t *focused)
{
    for (unsigned i = 0; i < N_ITEMS; i++)
        if (btns[i] == focused) lv_label_set_text(title, items[i].name);
}

/* Knob turned (or item tapped): the highlight moved to another button */
static void focus_cb(lv_event_t *e)
{
    update_title(lv_event_get_target(e));
}

/* Tap on a button opens its screen. The screen id travels in the callback's user data. */
static void click_cb(lv_event_t *e)
{
    ui_nav_open((screen_id_t)(uintptr_t)lv_event_get_user_data(e));
}

/* Tapping the centre opens the item currently highlighted by the knob. The knob has no push button,
 * so this is how a knob-only selection gets confirmed. */
static void center_cb(lv_event_t *e)
{
    lv_obj_t *f = lv_group_get_focused(lv_group_get_default());
    for (unsigned i = 0; i < N_ITEMS; i++)
        if (btns[i] == f) ui_nav_open(items[i].id);
}

lv_obj_t *ui_home_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_group_t *g = lv_group_get_default();

    /* Invisible tap target in the middle of the ring (the caption label itself is not clickable) */
    lv_obj_t *center = lv_obj_create(scr);
    lv_obj_remove_style_all(center);
    lv_obj_set_size(center, 130, 130);
    lv_obj_center(center);
    lv_obj_add_flag(center, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(center, center_cb, LV_EVENT_CLICKED, NULL);

    title = lv_label_create(scr);
    lv_obj_set_style_text_color(title, THEME_ACCENT, 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
    lv_label_set_text(title, "");
    lv_obj_center(title);

    for (unsigned i = 0; i < N_ITEMS; i++) {
        /* Evenly spaced angles, first item at the top (-90 degrees), converted to radians */
        float a = (-90.0f + 360.0f * i / N_ITEMS) * (float)M_PI / 180.0f;
        lv_obj_t *b = lv_button_create(scr);
        lv_obj_set_size(b, MENU_BTN, MENU_BTN);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
        theme_button(b);   /* border-only; the focused (knob-highlighted) button is filled orange with a black icon */
        lv_obj_align(b, LV_ALIGN_CENTER, (int)(MENU_RADIUS * cosf(a)), (int)(MENU_RADIUS * sinf(a)));
        lv_obj_t *l = lv_label_create(b);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_28, 0);
        lv_label_set_text(l, items[i].symbol);
        lv_obj_center(l);
        lv_obj_add_event_cb(b, click_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)items[i].id);
        lv_obj_add_event_cb(b, focus_cb, LV_EVENT_FOCUSED, NULL);
        lv_group_add_obj(g, b);   /* makes the button reachable with the knob */
        btns[i] = b;
    }
    lv_group_focus_obj(btns[0]);
    update_title(btns[0]);
    return scr;
}
