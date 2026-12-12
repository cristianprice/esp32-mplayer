/* Hardware report storage and printing. See report.h. */
#include <stdarg.h>
#include <stdio.h>
#include "esp_log.h"
#include "report.h"

static const char *TAG = "report";

/* Display names, in the same order as report_item_t */
static const char *names[REPORT_COUNT] = {"PSRAM", "Flash", "LCD", "Backlight", "Touch",
                                          "Haptics", "SDcard", "Knob", "Battery", "WiFi"};

/* Latest result text per feature (empty string until the feature reports) */
static char results[REPORT_COUNT][96];

void report_set(report_item_t item, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(results[item], sizeof(results[item]), fmt, ap);
    va_end(ap);
    /* Log immediately so the result is visible even if a later step crashes */
    ESP_LOGI(TAG, "[%s] %s", names[item], results[item]);
}

void report_print_all(void)
{
    ESP_LOGI(TAG, "---- hardware report ----");
    for (int i = 0; i < REPORT_COUNT; i++) ESP_LOGI(TAG, "%-10s %s", names[i], results[i]);
}
