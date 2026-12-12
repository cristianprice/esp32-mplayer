/* "Coming soon" page for features that are not built yet. See ui_screens.h. */
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"

lv_obj_t *ui_placeholder_create(const char *title, const char *symbol)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* Icon above, title in the middle, status line below: all centred, inside the round display's safe area */
    lv_obj_t *icon = lv_label_create(scr);
    lv_obj_set_style_text_font(icon, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(icon, THEME_ACCENT, 0);
    lv_label_set_text(icon, symbol);
    lv_obj_align(icon, LV_ALIGN_CENTER, 0, -50);

    lv_obj_t *t = lv_label_create(scr);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(t, THEME_ACCENT, 0);
    lv_label_set_text(t, title);
    lv_obj_align(t, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t *s = lv_label_create(scr);
    lv_obj_set_style_text_color(s, THEME_DIM, 0);
    lv_label_set_text(s, "Coming soon");
    lv_obj_align(s, LV_ALIGN_CENTER, 0, 36);

    ui_nav_add_back_button(scr);
    return scr;
}
