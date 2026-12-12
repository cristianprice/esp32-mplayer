#pragma once
/* Screen constructors used by ui_nav.c. Each returns a new, not yet loaded LVGL screen object. */
#include "lvgl.h"

/* Radial menu: seven round buttons arranged on a circle around the screen centre. */
lv_obj_t *ui_home_create(void);

/* Brightness arc around the rim plus a "screen off after" roller. */
lv_obj_t *ui_settings_create(void);

/* Wi-Fi: status line, rescan button and the list of networks found. Tapping a network opens the password page. */
lv_obj_t *ui_wifi_create(void);

/* Password entry (text box + on-screen keyboard) for the network picked in ui_wifi_create(). */
lv_obj_t *ui_wifi_pass_create(void);

/* Simple "coming soon" page with an icon and a title, for features not built yet. */
lv_obj_t *ui_placeholder_create(const char *title, const char *symbol);
