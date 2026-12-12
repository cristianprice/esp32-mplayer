/*
 * Firmware entry point. Brings up each feature module in dependency order, then starts the UI.
 * Every module reports its own result through report_set(); report_print_all() prints the summary.
 * Audio output and the microphone are intentionally not started yet (audio work comes last).
 */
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
    knob_start();
    clock_init();                                       /* time zone for the clock screen */
    ui_init();                                          /* needs display, touch and knob to exist */
    net_init();                                         /* after the UI so the status icon can show Wi-Fi state */
    report_print_all();
}
