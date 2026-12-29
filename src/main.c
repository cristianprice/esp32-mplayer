/*
 * Firmware entry point. Brings up each feature module in dependency order, then starts the UI.
 * Every module reports its own result through report_set(); report_print_all() prints the summary.
 */
#include "esp_log.h"
#include "esp_flash.h"
#include "esp_psram.h"
#include "display.h"
#include "haptics.h"
#include "knob.h"
#include "net.h"
#include "report.h"
#include "settings.h"
#include "sdcard.h"
#include "touch.h"
#include "ui.h"
#include "clock.h"
#include "audio.h"
#include "countdown.h"
#include "power.h"
#include "bt.h"
#include "ftp_server.h"
#include "console.h"
#include "usb_audio.h"

void app_main(void)
{
    /* Basic chip facts first, so they appear at the top of the report */
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    report_set(REPORT_FLASH, "%u MB", (unsigned)(flash >> 20));
    size_t psram = esp_psram_get_size();
    if (psram) report_set(REPORT_PSRAM, "OK %u MB", (unsigned)(psram >> 20));
    else report_set(REPORT_PSRAM, "NOT DETECTED");

    settings_init();                                    /* NVS must be ready before reading saved brightness */
    backlight_init();
    backlight_set(settings_get()->brightness);          /* apply the saved brightness immediately */
    display_init();
    touch_init();
    haptics_init();
    sdcard_init();
    esp_err_t audio_err = audio_init();
    if (audio_err != ESP_OK) ESP_LOGW("main", "Audio unavailable: %s", esp_err_to_name(audio_err));
    knob_start();
    power_init();                                       /* after the knob (its pins are wake-up sources) */
    clock_init();                                       /* time zone for the clock screen */
    countdown_init();                                   /* timer engine, before the UI that uses it */
    ui_init();                                          /* needs display, touch and knob to exist */
    net_init();                                         /* after the UI so the status icon can show Wi-Fi state */
    ftp_init();                                         /* after net: restores the saved FTP switch, follows Wi-Fi */
    bt_init();                                          /* after audio + settings; starts Bluetooth if it was left on */
    usb_audio_init();                                   /* after audio + settings; USB sound card if it was left on */
    console_start();                                    /* serial debug commands (DIAG_CONSOLE) */
    report_print_all();
}
