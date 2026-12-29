#pragma once
/*
 * Screen navigation. Screens are created when opened and deleted when left, to keep RAM use low.
 * The knob has no push button, so navigation relies on touch for selecting and going back.
 */
#include "lvgl.h"

/* All screens of the player. */
typedef enum {
    SCREEN_HOME, SCREEN_LIBRARY, SCREEN_RADIO, SCREEN_VIDEO, SCREEN_PHOTOS, SCREEN_CLOCK, SCREEN_SETTINGS,
    SCREEN_FTP,         /* FTP server on/off and address */
    SCREEN_WIFI,        /* network list + connection status */
    SCREEN_WIFI_PASS,   /* password entry for the network chosen in SCREEN_WIFI */
    SCREEN_PHOTO_VIEW,  /* full-screen photo, opened from the SCREEN_PHOTOS list */
    SCREEN_PLAYER,
    SCREEN_TIMER,       /* countdown timer */
    SCREEN_VIDEO_PLAY,  /* full-screen video, opened from SCREEN_VIDEO or the Library */
    SCREEN_RADIO_PLAY,  /* the station chosen in SCREEN_RADIO: title, status, play/stop */
    SCREEN_BT,          /* Bluetooth on/off, scan for headphones/speakers, connect, disconnect, forget */
    SCREEN_PORTAL,      /* Wi-Fi setup from a phone (captive portal), opened from SCREEN_WIFI */
    SCREEN_USB_AUDIO    /* USB sound card: volume arc, mute, rate, connection state */
} screen_id_t;

/* Gives the navigator the shared knob/touch focus group. */
void ui_nav_init(lv_group_t *group);

/* Builds and shows a screen with a slide animation, then deletes the previous one. */
void ui_nav_open(screen_id_t id);

/* Shortcut for ui_nav_open(SCREEN_HOME). */
void ui_nav_home(void);

/* Adds the small round back button (returns to home) at the bottom of a sub-screen. */
lv_obj_t *ui_nav_add_back_button(lv_obj_t *screen);

/* Same, but the button returns to the given screen instead of home. */
lv_obj_t *ui_nav_add_back_button_to(lv_obj_t *screen, screen_id_t target);
