#pragma once
/*
 * Display feature: backlight (PWM) and the ST77916 360x360 LCD on a QSPI bus.
 * LVGL (ui/) draws through the panel/io handles exposed here; nothing else should draw directly.
 */
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"

/* Sets up the 20 kHz PWM channel that drives the backlight (starts at ~95%). */
esp_err_t backlight_init(void);

/* Sets the backlight brightness, 0..100 percent (0 = off). */
void backlight_set(int percent);

/* Turns the panel output on or off (used for screen-off when idle). The backlight is separate. */
void display_power(bool on);

/* Creates the QSPI bus, the panel and runs the ST77916 init sequence. Draws an R/G/B test pattern. */
esp_err_t display_init(void);

/* Handles used by the LVGL port. Valid after display_init succeeds. */
esp_lcd_panel_handle_t display_panel(void);
esp_lcd_panel_io_handle_t display_io(void);

/* Fills a rectangle with one RGB565 colour (clipped to the screen). Used before LVGL takes over. */
void display_fill_rect(int x, int y, int w, int h, uint16_t rgb565);

/* Draws three horizontal red/green/blue bands to check colour order and orientation. */
void display_test_pattern(void);
