/* Shared I2C bus creation. See i2c_bus.h. */
#include "i2c_bus.h"
#include "pins.h"

/* NULL until the bus has been created */
static i2c_master_bus_handle_t bus;

esp_err_t i2c_bus_init(void)
{
    if (bus) return ESP_OK;   /* already created by the other user of the bus */
    i2c_master_bus_config_t cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_TP_SDA,
        .scl_io_num = PIN_TP_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,                  /* standard glitch filter length */
        .flags = {.enable_internal_pullup = 1},  /* the module relies on the chip's pull-ups */
    };
    return i2c_new_master_bus(&cfg, &bus);
}

i2c_master_bus_handle_t i2c_bus_get(void)
{
    return bus;
}
