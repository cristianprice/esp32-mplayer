/* Screen navigation. See ui_nav.h. */
#include "ui_nav.h"
#include "ui_screens.h"
#include "ui_theme.h"

static lv_group_t *grp;      /* shared knob/touch focus group */
static lv_obj_t *current;    /* the screen being shown, NULL before the first open */

/* Creates the screen object for an id */
static lv_obj_t *build(screen_id_t id)
{
    switch (id) {
    case SCREEN_HOME:     return ui_home_create();
    case SCREEN_SETTINGS: return ui_settings_create();
    case SCREEN_WIFI:     return ui_wifi_create();
    case SCREEN_FTP:      return ui_ftp_create();
    case SCREEN_WIFI_PASS: return ui_wifi_pass_create();
    case SCREEN_LIBRARY:  return ui_library_create();
    case SCREEN_PLAYER:   return ui_player_create();
    case SCREEN_RADIO:    return ui_radio_create();
    case SCREEN_RADIO_PLAY: return ui_radio_play_create();
    case SCREEN_BT:       return ui_bt_create();
    case SCREEN_VIDEO:    return ui_video_create();
    case SCREEN_VIDEO_PLAY: return ui_video_play_create();
    case SCREEN_PHOTOS:   return ui_photos_create();
    case SCREEN_PHOTO_VIEW: return ui_photo_view_create();
    case SCREEN_CLOCK:    return ui_clock_create();
    case SCREEN_TIMER:    return ui_timer_create();
    case SCREEN_PORTAL:   return ui_portal_create();
    case SCREEN_USB_AUDIO: return ui_usbaudio_create();
    }
    return NULL;
}

void ui_nav_init(lv_group_t *group)
{
    grp = group;
}

void ui_nav_open(screen_id_t id)
{
    /* Drop the old screen's controls from the focus group before building the new ones */
    lv_group_remove_all_objs(grp);
    lv_obj_t *old = current;
    current = build(id);
    /* Last argument: delete the old screen once the animation is done (nothing to delete on first open) */
    lv_screen_load_anim(current, id == SCREEN_HOME ? LV_SCR_LOAD_ANIM_FADE_IN : LV_SCR_LOAD_ANIM_MOVE_LEFT, 250, 0,
                        old != NULL);
    /* Settings, password, timer: knob edits the focused control, e.g. a slider or roller (edit mode).
     * Menus and lists (home, Wi-Fi): knob moves the highlight between items (navigate mode). */
    lv_group_set_editing(grp, id == SCREEN_SETTINGS || id == SCREEN_WIFI_PASS || id == SCREEN_TIMER);
}

void ui_nav_home(void)
{
    ui_nav_open(SCREEN_HOME);
}

static void back_cb(lv_event_t *e)
{
    ui_nav_open((screen_id_t)(intptr_t)lv_event_get_user_data(e));
}

lv_obj_t *ui_nav_add_back_button(lv_obj_t *screen)
{
    return ui_nav_add_back_button_to(screen, SCREEN_HOME);
}

lv_obj_t *ui_nav_add_back_button_to(lv_obj_t *screen, screen_id_t target)
{
    lv_obj_t *b = lv_button_create(screen);
    lv_obj_set_size(b, 76, 48);
    lv_obj_align(b, LV_ALIGN_BOTTOM_MID, 0, -22);
    lv_obj_set_ext_click_area(b, 6);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    theme_button(b);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, LV_SYMBOL_LEFT " Back");
    lv_obj_center(l);
    lv_obj_add_event_cb(b, back_cb, LV_EVENT_CLICKED, (void *)(intptr_t)target);
    return b;
}
