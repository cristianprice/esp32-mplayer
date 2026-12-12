/* Backlight PWM and ST77916 LCD driver setup. See display.h. */
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_st77916.h"
#include "display.h"
#include "pins.h"
#include "report.h"
#include "st77916_init_cmds.h"

/* Panel and its control interface, created in display_init() */
static esp_lcd_panel_handle_t panel;
static esp_lcd_panel_io_handle_t panel_io;

esp_lcd_panel_handle_t display_panel(void)
{
    return panel;
}

esp_lcd_panel_io_handle_t display_io(void)
{
    return panel_io;
}

esp_err_t backlight_init(void)
{
    /* 10-bit duty (0..1023) at 20 kHz: well above audible/flicker range */
    ledc_timer_config_t t = {.speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
                             .timer_num = LEDC_TIMER_1, .freq_hz = 20000, .clk_cfg = LEDC_AUTO_CLK};
    ledc_channel_config_t c = {.gpio_num = PIN_LCD_BLK, .speed_mode = LEDC_LOW_SPEED_MODE, .channel = LEDC_CHANNEL_0,
                               .timer_sel = LEDC_TIMER_1, .duty = 970 /* ~95% */};
    esp_err_t e = ledc_timer_config(&t);
    if (e == ESP_OK) e = ledc_channel_config(&c);
    if (e == ESP_OK) report_set(REPORT_BACKLIGHT, "OK (GPIO%d PWM 95%%)", PIN_LCD_BLK);
    else report_set(REPORT_BACKLIGHT, "FAILED %s", esp_err_to_name(e));
    return e;
}

void backlight_set(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 1023 * percent / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);   /* latch the new duty */
}

void display_power(bool on)
{
    if (panel) esp_lcd_panel_disp_on_off(panel, on);
}

esp_err_t display_init(void)
{
    /* 1) QSPI bus. Max transfer = one full frame of RGB565 (2 bytes/pixel) so any LVGL flush fits */
    spi_bus_config_t bus = ST77916_PANEL_BUS_QSPI_CONFIG(PIN_LCD_CLK, PIN_LCD_D0, PIN_LCD_D1, PIN_LCD_D2, PIN_LCD_D3,
                                                         LCD_H_RES * LCD_V_RES * 2 / 8);
    esp_err_t e = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);

    /* 2) Panel IO: the command/data channel on top of the bus, with the chip select */
    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_io_spi_config_t io_cfg = ST77916_PANEL_IO_QSPI_CONFIG(PIN_LCD_CS, NULL, NULL);
    io_cfg.pclk_hz = 40 * 1000 * 1000;   /* 40 MHz pixel clock; the vendor demo uses up to 50 MHz */
    if (e == ESP_OK) e = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_cfg, &io);
    panel_io = io;

    /* 3) Panel driver with the vendor's register init sequence for this particular glass */
    st77916_vendor_config_t vendor = {
        .init_cmds = lcd_init_cmds,
        .init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]),
        .flags = {.use_qspi_interface = 1},
    };
    esp_lcd_panel_dev_config_t pc = {.reset_gpio_num = PIN_LCD_RST, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
                                     .bits_per_pixel = 16, .vendor_config = &vendor};
    if (e == ESP_OK) e = esp_lcd_new_panel_st77916(io, &pc, &panel);
    if (e == ESP_OK) e = esp_lcd_panel_reset(panel);
    if (e == ESP_OK) e = esp_lcd_panel_init(panel);
    if (e == ESP_OK) {
        /* The vendor demo mirrors both axes to get the upright orientation for this panel mounting */
        esp_lcd_panel_mirror(panel, true, true);
        esp_lcd_panel_disp_on_off(panel, true);
        display_test_pattern();
        report_set(REPORT_LCD, "OK (R/G/B bands drawn - confirm visually)");
    } else {
        report_set(REPORT_LCD, "FAILED %s", esp_err_to_name(e));
    }
    return e;
}

void display_fill_rect(int x, int y, int w, int h, uint16_t rgb565)
{
    static uint16_t line[LCD_H_RES];   /* one scan line of the colour, reused for every row */
    if (!panel) return;
    /* Clip to the screen */
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x + w > LCD_H_RES) w = LCD_H_RES - x;
    if (y + h > LCD_V_RES) h = LCD_V_RES - y;
    if (w <= 0 || h <= 0) return;
    for (int i = 0; i < w; i++) line[i] = rgb565;
    /* Row-by-row draw keeps the RAM need to a single line */
    for (int r = 0; r < h; r++) esp_lcd_panel_draw_bitmap(panel, x, y + r, x + w, y + r + 1, line);
}

void display_test_pattern(void)
{
    /* Red, green, blue in RGB565 (0xF800 / 0x07E0 / 0x001F). Wrong order here means wrong colour config */
    display_fill_rect(0, 0, LCD_H_RES, LCD_V_RES / 3, 0xF800);
    display_fill_rect(0, LCD_V_RES / 3, LCD_H_RES, LCD_V_RES / 3, 0x07E0);
    display_fill_rect(0, 2 * LCD_V_RES / 3, LCD_H_RES, LCD_V_RES / 3, 0x001F);
}
