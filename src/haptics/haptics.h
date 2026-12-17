#pragma once
/*
 * Haptics feature: DRV2605L vibration motor driver on the shared I2C bus (not a plain GPIO motor).
 */
#include "esp_err.h"

/* Looks for the driver at I2C 0x5A and puts it in internal-trigger mode with the ERM effect library. */
esp_err_t haptics_init(void);

/* Plays one strong click. Does nothing if the driver was not found. */
void haptics_click(void);

/* Plays three strong buzzes (about one second in all), used for the timer alarm. Call it again to repeat. */
void haptics_alarm(void);
