#pragma once
/*
 * Rotary knob input. The knob has rotation only (no push button). Hardware quirk: instead of the usual
 * quadrature signal it gives one pulse per detent, on A for one direction and on B for the other.
 * The LVGL encoder input device (ui/ui.c) consumes the counted detents.
 */
#include "esp_err.h"

/* Configures GPIO6/7 as pulled-up inputs and starts a task that counts the pulses. */
esp_err_t knob_start(void);

/* Returns the number of detents turned since the previous call (positive = clockwise) and resets the counter. */
int knob_take_delta(void);
