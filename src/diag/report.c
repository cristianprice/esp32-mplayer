/* Hardware report storage and printing. See report.h. */
#include <stdarg.h>
#include <stdio.h>
#include "esp_heap_caps.h"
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
    report_memory("boot");
}

void report_memory(const char *label)
{
    /* "DMA" is internal DMA-capable RAM (what drivers' bounce/descriptor buffers need); it is part of the
     * internal figure, so the two cannot be added up. */
    ESP_LOGI(TAG, "memory (%s): internal free %u B, min %u B, largest %u B; DMA free %u B, largest %u B; "
             "PSRAM free %u KB", label,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}
