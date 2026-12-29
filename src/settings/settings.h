#pragma once
/*
 * Persistent user settings, stored in NVS (flash key-value storage) under the "player" namespace.
 * Values survive power cycles. More settings (Wi-Fi, FTP, ...) will be added here later.
 */
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    uint8_t brightness;          /* backlight, 5..100 percent */
    uint16_t screen_timeout_s;   /* inactivity time before the screen dims/turns off, seconds; 0 = never */
    uint32_t timer_s;            /* last countdown duration set on the timer screen, seconds */
    uint8_t power_mode;          /* power_mode_t (see power.h): 0 Auto, 1 Saver, 2 Performance */
    uint8_t bt_mode;             /* bt_mode_t (see bt.h): 0 off (default), 1 on (headphones/speakers) */
    uint8_t show_art;            /* player screens' centre: 0 spectrum visualiser (default), 1 cover art */
    uint8_t usb_audio;           /* USB sound card (usb_audio.h): 0 off (default), 1 on */
    uint8_t ftp_enabled;         /* FTP server wanted (1) or not (0, default); it runs only while Wi-Fi is up */
} settings_t;

/* Initialises NVS (erasing it if its format is outdated) and loads the saved values over the defaults. */
esp_err_t settings_init(void);

/* Current settings. The pointer stays valid for the whole run. */
const settings_t *settings_get(void);

/* Update a value in RAM and save it to flash. */
void settings_set_brightness(uint8_t percent);
void settings_set_screen_timeout(uint16_t seconds);
void settings_set_timer(uint32_t seconds);
void settings_set_power_mode(uint8_t mode);
void settings_set_bt_mode(uint8_t mode);
void settings_set_show_art(uint8_t show_art);
void settings_set_usb_audio(uint8_t on);
void settings_set_ftp_enabled(uint8_t on);
