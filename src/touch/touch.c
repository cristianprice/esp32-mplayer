/* CST816 touch controller setup. See touch.h. */
#include "esp_lcd_panel_io.h"
#include "esp_lcd_touch_cst816s.h"
#include "touch.h"
#include "i2c_bus.h"
#include "pins.h"
#include "report.h"

static esp_lcd_touch_handle_t touch;

esp_err_t touch_init(void)
{
    esp_err_t e = i2c_bus_init();
    if (e == ESP_OK) {
        /* Touch is not mirrored: with the panel mirrored in display_init(), mirroring touch too made taps land 180 degrees off */
        esp_lcd_touch_config_t tc = {.x_max = LCD_H_RES, .y_max = LCD_V_RES, .rst_gpio_num = PIN_TP_RST,
                                     .int_gpio_num = PIN_TP_INT, .flags = {.mirror_x = 0, .mirror_y = 0}};
        esp_lcd_panel_io_handle_t io = NULL;
        esp_lcd_panel_io_i2c_config_t cfg = ESP_LCD_TOUCH_IO_I2C_CST816S_CONFIG();   /* default I2C address of the chip */
        e = esp_lcd_new_panel_io_i2c(i2c_bus_get(), &cfg, &io);
        if (e == ESP_OK) e = esp_lcd_touch_new_i2c_cst816s(io, &tc, &touch);   /* also reads the chip ID */
    }
    if (e == ESP_OK) report_set(REPORT_TOUCH, "OK (CST816 found)");
    else report_set(REPORT_TOUCH, "FAILED %s", esp_err_to_name(e));
    return e;
}

esp_lcd_touch_handle_t touch_handle(void)
{
    return touch;
}
