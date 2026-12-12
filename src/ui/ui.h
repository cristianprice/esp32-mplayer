#pragma once
/*
 * UI start-up: runs LVGL on the round display and connects the input devices.
 */
#include "esp_err.h"

/* Starts LVGL (own task), registers the display, the touch pointer and the knob as an LVGL encoder input,
 * opens the home screen and enables idle screen-off. Display, touch and knob must be initialised first. */
esp_err_t ui_init(void);
