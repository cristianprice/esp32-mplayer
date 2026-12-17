/* DRV2605L haptic driver. See haptics.h. Register meanings are from the DRV2605L datasheet. */
#include "haptics.h"
#include "i2c_bus.h"
#include "pins.h"
#include "report.h"

/* NULL until the driver was found and added to the bus */
static i2c_master_dev_handle_t dev;

esp_err_t haptics_init(void)
{
    esp_err_t e = i2c_bus_init();
    /* Probe first: a missing chip would otherwise only show up as failing writes later */
    if (e == ESP_OK) e = i2c_master_probe(i2c_bus_get(), I2C_ADDR_DRV2605, 100);
    if (e == ESP_OK) {
        i2c_device_config_t dc = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = I2C_ADDR_DRV2605,
                                  .scl_speed_hz = 400000};
        e = i2c_master_bus_add_device(i2c_bus_get(), &dc, &dev);
    }
    if (e == ESP_OK) {
        /* {register, value}: 0x01 MODE = 0 (internal trigger, wake from standby), 0x03 LIBRARY = 1 (ERM library) */
        const uint8_t setup[][2] = {{0x01, 0x00}, {0x03, 0x01}};
        for (int i = 0; i < 2; i++) i2c_master_transmit(dev, setup[i], 2, 100);
        report_set(REPORT_HAPTICS, "OK (DRV2605L acks at 0x5A, shares GPIO10/11)");
    } else {
        report_set(REPORT_HAPTICS, "NOT FOUND at 0x5A (%s)", esp_err_to_name(e));
    }
    return e;
}

void haptics_click(void)
{
    if (!dev) return;
    /* 0x04 WAVEFORM SEQ slot 1 = effect 1 (strong click), 0x05 slot 2 = 0 (end of sequence), 0x0C GO = 1 (start) */
    const uint8_t seq[][2] = {{0x04, 1}, {0x05, 0}, {0x0C, 1}};
    for (int i = 0; i < 3; i++) i2c_master_transmit(dev, seq[i], 2, 100);
}

void haptics_alarm(void)
{
    if (!dev) return;
    /* Waveform sequence slots 0x04..0x0A: effect 14 (strong buzz 100 %) three times with 150 ms pauses
     * (a slot value with bit 7 set is a wait of (value & 0x7F) * 10 ms), then 0 = end; 0x0C GO = 1 */
    const uint8_t seq[][2] = {{0x04, 14}, {0x05, 0x80 | 15}, {0x06, 14}, {0x07, 0x80 | 15},
                              {0x08, 14}, {0x09, 0}, {0x0C, 1}};
    for (int i = 0; i < 7; i++) i2c_master_transmit(dev, seq[i], 2, 100);
}
