/* Rotary knob pulse counting. See knob.h. */
#include <stdatomic.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "knob.h"
#include "pins.h"
#include "report.h"

static const char *TAG = "knob";

/* Detents turned since the last knob_take_delta(). Atomic because the polling task writes it
 * while the LVGL task reads it. */
static atomic_int delta;

/* Which direction each pin means. The mapping is a guess from the vendor data; if the knob feels
 * reversed on the device, swap these two values. */
#define KNOB_A_STEP  1
#define KNOB_B_STEP  (-1)

/* Polls both pins every millisecond and counts a detent on each falling edge (pins idle high via pull-ups).
 * Polling at 1 ms is fast enough for hand-turned detents and avoids interrupt setup on a new chip. */
static void knob_task(void *arg)
{
    int la = gpio_get_level(PIN_KNOB_A), lb = gpio_get_level(PIN_KNOB_B), edges = 0;
    for (;;) {
        int a = gpio_get_level(PIN_KNOB_A), b = gpio_get_level(PIN_KNOB_B);
        if (a != la && !a) {   /* A just went low */
            atomic_fetch_add(&delta, KNOB_A_STEP);
            ESP_LOGD(TAG, "A pulse (%d)", ++edges);
        }
        if (b != lb && !b) {   /* B just went low */
            atomic_fetch_add(&delta, KNOB_B_STEP);
            ESP_LOGD(TAG, "B pulse (%d)", ++edges);
        }
        /* First pulse confirms the pins work: update the hardware report */
        if (edges == 1) report_set(REPORT_KNOB, "OK (pulses seen on GPIO%d/%d)", PIN_KNOB_A, PIN_KNOB_B);
        la = a;
        lb = b;
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

esp_err_t knob_start(void)
{
    gpio_config_t g = {.pin_bit_mask = (1ULL << PIN_KNOB_A) | (1ULL << PIN_KNOB_B), .mode = GPIO_MODE_INPUT,
                       .pull_up_en = GPIO_PULLUP_ENABLE};
    esp_err_t e = gpio_config(&g);
    if (e != ESP_OK) {
        report_set(REPORT_KNOB, "FAILED %s", esp_err_to_name(e));
        return e;
    }
    report_set(REPORT_KNOB, "no pulses yet - turn the knob");
    xTaskCreate(knob_task, "knob", 3072, NULL, 5, NULL);
    return ESP_OK;
}

int knob_take_delta(void)
{
    return atomic_exchange(&delta, 0);   /* read and reset in one step so no pulse is lost */
}
