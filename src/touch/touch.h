#pragma once
/*
 * Touch feature: CST816 capacitive touch controller on the shared I2C bus.
 * The touch handle is given to the LVGL port, which polls it and turns it into pointer input.
 */
#include "esp_err.h"
#include "esp_lcd_touch.h"

/* Creates the I2C bus (if needed) and the CST816 driver. Also reports the result. */
esp_err_t touch_init(void);

/* Handle for the LVGL port (NULL if touch_init failed). */
esp_lcd_touch_handle_t touch_handle(void);
