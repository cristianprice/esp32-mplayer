#pragma once
/* Screen constructors used by ui_nav.c. Each returns a new, not yet loaded LVGL screen object. */
#include "lvgl.h"

/* Radial menu: six round buttons arranged on a circle around the screen centre. */
lv_obj_t *ui_home_create(void);

/* Brightness arc around the rim plus a "screen off after" roller. */
lv_obj_t *ui_settings_create(void);

/* Simple "coming soon" page with an icon and a title, for features not built yet. */
lv_obj_t *ui_placeholder_create(const char *title, const char *symbol);
