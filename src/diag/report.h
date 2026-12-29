#pragma once
/*
 * Hardware report: every feature module registers a one-line result here when it initialises,
 * and main() prints them all together. This is how we confirm that each pin/peripheral really works.
 */

/* One entry per checked feature. Keep in sync with the names table in report.c */
typedef enum {
    REPORT_PSRAM, REPORT_FLASH, REPORT_LCD, REPORT_BACKLIGHT, REPORT_TOUCH,
    REPORT_HAPTICS, REPORT_SDCARD, REPORT_KNOB, REPORT_BATTERY, REPORT_WIFI,
    REPORT_COUNT
} report_item_t;

/* Stores (and logs) the result text for a feature. printf-style formatting. */
void report_set(report_item_t item, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* Logs the stored result of every feature as a summary table, then the memory figures. */
void report_print_all(void);

/* Logs internal RAM free / minimum ever free / largest block and PSRAM free, tagged with label. */
void report_memory(const char *label);
