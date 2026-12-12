#pragma once
/*
 * Board pin map and fixed hardware constants.
 *
 * Board: GUITION JC3636F118 ("ESP32-S31 1.8 inch Rotary Screen" with ESP32-S31NRV16 module).
 * Source: vendor ESP-IDF demo, knob_demo/main/device/pinconfig.h
 *   https://github.com/johnsonwust/jc3636f118-esp32-s31-knob-resources
 * Verified on the real unit by the bring-up demo: LCD, backlight, touch, DRV2605L, SD card, DAC init, mic data.
 * Not verified: the knob direction mapping (see input/knob.c) and the battery ADC pin (GPIO55, unused so far).
 */

/* ---- TF (microSD) card slot: 4-bit SDMMC ---- */
#define PIN_SDMMC_CLK   24
#define PIN_SDMMC_CMD   25
#define PIN_SDMMC_D0    20
#define PIN_SDMMC_D1    21
#define PIN_SDMMC_D2    22
#define PIN_SDMMC_D3    23

/* ---- Touch controller CST816 on I2C. The I2C bus (SDA/SCL) is shared with the DRV2605L haptic driver ---- */
#define PIN_TP_SDA      11
#define PIN_TP_SCL      10
#define PIN_TP_INT      8    /* goes low while a finger is down */
#define PIN_TP_RST      9

/* ---- LCD: ST77916 panel on a quad-SPI (QSPI) bus. CS is the chip select, D0..D3 carry the data ---- */
#define PIN_LCD_CLK     12
#define PIN_LCD_CS      13
#define PIN_LCD_D0      14
#define PIN_LCD_D1      15
#define PIN_LCD_D2      16
#define PIN_LCD_D3      17
#define PIN_LCD_RST     18
#define PIN_LCD_BLK     5    /* backlight, driven with PWM */
/* PIN_LCD_TE (tearing effect) is GPIO19 but is not used yet */

/* ---- Audio output: PCM5100A I2S DAC ---- */
#define PIN_PA_CTRL     50   /* XSMT: high = DAC unmuted, low = muted */
#define PIN_I2S_BCK     53   /* bit clock */
#define PIN_I2S_WS      51   /* word select / left-right clock */
#define PIN_I2S_DO      52   /* data out to the DAC */

/* ---- Microphone: PDM, clock + data ---- */
#define PIN_MIC_CLK     39
#define PIN_MIC_DATA    37

/* ---- Rotary knob. It is not a normal quadrature encoder: it gives one pulse per detent on A for one
 *      direction and on B for the other. There is no push button. ---- */
#define PIN_KNOB_A      6
#define PIN_KNOB_B      7

/* ---- Battery voltage sense (vendor pinconfig; unverified): GPIO55 = ADC2 channel 5, behind a resistor divider ---- */
#define PIN_BAT_ADC     55

/* ---- I2C address of the DRV2605L haptic motor driver (found with a bus probe) ---- */
#define I2C_ADDR_DRV2605 0x5A

/* ---- Display geometry: 360x360 pixels shown through a round window ---- */
#define LCD_H_RES       360
#define LCD_V_RES       360
