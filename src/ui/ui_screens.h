#pragma once
/* Screen constructors used by ui_nav.c. Each returns a new, not yet loaded LVGL screen object. */
#include "lvgl.h"
#include "esp_err.h"
#include "ui_nav.h"   /* screen_id_t */

/* Radial menu: nine round buttons arranged on a circle around the screen centre. */
lv_obj_t *ui_home_create(void);

/* Brightness arc around the rim plus a "screen off after" roller. */
lv_obj_t *ui_settings_create(void);

/* Library: browse folders and files on the SD card. */
lv_obj_t *ui_library_create(void);

/* Now Playing: track title, queue position, state/time and previous / play-pause / stop / next. */
lv_obj_t *ui_player_create(void);
/* True once any track has been started (the Library then shows a Now Playing shortcut). */
bool ui_player_has_track(void);
/* Plays path (unless it is already the playing track) and opens Now Playing. */
esp_err_t ui_player_open(const char *path);

/* Photos: list of the JPEG files in /pic on the SD card, plus a "Slideshow" entry. */
lv_obj_t *ui_photos_create(void);

/* Full-screen photo chosen in the list (or a slideshow), with previous/next buttons. */
lv_obj_t *ui_photo_view_create(void);

/* Video: list of the MJPEG videos in /video and /mjpeg on the SD card. */
lv_obj_t *ui_video_create(void);
/* Full-screen player for the file chosen with ui_video_open(): tap shows/hides the controls. */
lv_obj_t *ui_video_play_create(void);
/* Opens the player for path; its Back button returns to the back screen. */
void ui_video_open(const char *path, screen_id_t back);

/* Clock: digital time and date (synced over Wi-Fi) with a seconds arc. */
lv_obj_t *ui_clock_create(void);
/* Internet radio: station list from radio.json, and the player for the station picked there. */
lv_obj_t *ui_radio_create(void);
lv_obj_t *ui_radio_play_create(void);
/* Bluetooth headphones/speakers: on/off, scan and connect, disconnect, forget. */
lv_obj_t *ui_bt_create(void);
/* USB audio: volume arc, mute, sample rate and connection state of the USB sound card. */
lv_obj_t *ui_usbaudio_create(void);
/* Opens the USB audio screen; its Back button returns to `back` (Settings when opened from there). */
void ui_usbaudio_open(screen_id_t back);
/* Starts the watcher that opens the USB audio screen when the PC starts streaming. Call once, LVGL lock held. */
void ui_usbaudio_watch_init(void);

/* FTP: on/off switch, the address to connect to, and a security warning. */
lv_obj_t *ui_ftp_create(void);

/* Wi-Fi: status line, rescan button and the list of networks found. Tapping a network opens the password page. */
lv_obj_t *ui_wifi_create(void);

/* Password entry (text box + on-screen keyboard) for the network picked in ui_wifi_create(). */
lv_obj_t *ui_wifi_pass_create(void);

/* Wi-Fi setup from a phone: starts the captive portal, shows the network to join and the progress; leaving
 * the screen (Cancel) stops the portal. */
lv_obj_t *ui_portal_create(void);

/* Timer: set a duration (rollers or presets), then a countdown with a shrinking rim arc, pause and cancel. */
lv_obj_t *ui_timer_create(void);
/* Starts the background watcher that raises the "Time's up" alert over any screen. Call once, LVGL lock held. */
void ui_timer_alert_init(void);
/* Dismisses the alert if one is showing (stops sound and vibration); returns false if there was none. */
bool ui_timer_alert_dismiss(void);

/* Simple "coming soon" page with an icon and a title, for features not built yet. */
lv_obj_t *ui_placeholder_create(const char *title, const char *symbol);
