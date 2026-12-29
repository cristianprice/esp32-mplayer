/* NVS-backed settings. See settings.h. */
#include "nvs.h"
#include "nvs_flash.h"
#include "settings.h"

#define NS "player"   /* NVS namespace for all player settings */

/* Defaults, used when nothing is stored yet */
static settings_t cur = {.brightness = 80, .screen_timeout_s = 60, .timer_s = 5 * 60};

/* Writes one 32-bit value and commits it so it survives a reset. Errors are ignored on purpose:
 * a failed save must not break the UI, the value just reverts on next boot. */
static void save_u32(const char *key, uint32_t v)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u32(h, key, v);
    nvs_commit(h);
    nvs_close(h);
}

esp_err_t settings_init(void)
{
    esp_err_t e = nvs_flash_init();
    /* Full or newer-format partition: erase and start clean (settings fall back to defaults) */
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        e = nvs_flash_init();
    }
    if (e != ESP_OK) return e;

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        uint32_t v;
        /* Range checks guard against corrupted or out-of-date stored values */
        if (nvs_get_u32(h, "bright", &v) == ESP_OK && v >= 5 && v <= 100) cur.brightness = v;
        if (nvs_get_u32(h, "timeout", &v) == ESP_OK && v <= 3600) cur.screen_timeout_s = v;
        if (nvs_get_u32(h, "timer", &v) == ESP_OK && v >= 1 && v < 24 * 3600) cur.timer_s = v;
        if (nvs_get_u32(h, "power", &v) == ESP_OK && v <= 2) cur.power_mode = v;
        if (nvs_get_u32(h, "bt", &v) == ESP_OK && v <= 1) cur.bt_mode = v;
        if (nvs_get_u32(h, "art", &v) == ESP_OK && v <= 1) cur.show_art = v;
        if (nvs_get_u32(h, "usb", &v) == ESP_OK && v <= 1) cur.usb_audio = v;
        if (nvs_get_u32(h, "ftp", &v) == ESP_OK && v <= 1) cur.ftp_enabled = v;
        nvs_close(h);
    }
    return ESP_OK;
}

const settings_t *settings_get(void)
{
    return &cur;
}

void settings_set_brightness(uint8_t percent)
{
    cur.brightness = percent;
    save_u32("bright", percent);
}

void settings_set_screen_timeout(uint16_t seconds)
{
    cur.screen_timeout_s = seconds;
    save_u32("timeout", seconds);
}

void settings_set_timer(uint32_t seconds)
{
    if (seconds == cur.timer_s) return;   /* unchanged: skip the flash write */
    cur.timer_s = seconds;
    save_u32("timer", seconds);
}

void settings_set_power_mode(uint8_t mode)
{
    if (mode == cur.power_mode) return;
    cur.power_mode = mode;
    save_u32("power", mode);
}

void settings_set_bt_mode(uint8_t mode)
{
    if (mode == cur.bt_mode) return;
    cur.bt_mode = mode;
    save_u32("bt", mode);
}

void settings_set_show_art(uint8_t show_art)
{
    if (show_art == cur.show_art) return;
    cur.show_art = show_art;
    save_u32("art", show_art);
}

void settings_set_usb_audio(uint8_t on)
{
    if (on == cur.usb_audio) return;
    cur.usb_audio = on;
    save_u32("usb", on);
}

void settings_set_ftp_enabled(uint8_t on)
{
    if (on == cur.ftp_enabled) return;
    cur.ftp_enabled = on;
    save_u32("ftp", on);
}
