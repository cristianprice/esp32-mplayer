#pragma once
/*
 * Shared I2C bus on GPIO10 (SCL) / GPIO11 (SDA).
 * Two chips live on it: the CST816 touch controller and the DRV2605L haptic driver.
 * Both modules call i2c_bus_init(); only the first call creates the bus.
 */
#include "esp_err.h"
#include "driver/i2c_master.h"

/* Creates the bus if it does not exist yet. Safe to call repeatedly. */
esp_err_t i2c_bus_init(void);

/* Returns the bus handle (NULL before i2c_bus_init succeeds). */
i2c_master_bus_handle_t i2c_bus_get(void);
