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

/* While the knob is turning, both pins are polled every millisecond and a detent is counted on each falling
 * edge (pins idle high via pull-ups). Polling gives natural debouncing.
 *
 * When the knob has been still for KNOB_QUIET_MS with both pins high, the task stops polling and waits for a
 * low-level GPIO interrupt instead, so the CPU can idle or light-sleep (the same pins are wake-up sources,
 * see power.c). The interrupt only wakes the task; the edge that caused it is still counted by the first poll
 * because la/lb keep the levels seen before the wait. */
#define KNOB_QUIET_MS 300

static TaskHandle_t knob_th;

/* Level-triggered: masks itself (it would fire continuously while the pin is low) and wakes the task */
static void knob_isr(void *arg)
{
    gpio_intr_disable(PIN_KNOB_A);
    gpio_intr_disable(PIN_KNOB_B);
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(knob_th, &woken);
    portYIELD_FROM_ISR(woken);
}

static void knob_task(void *arg)
{
    int la = gpio_get_level(PIN_KNOB_A), lb = gpio_get_level(PIN_KNOB_B), edges = 0;
    for (;;) {
        /* Poll until the knob has been still (and at rest, both pins high) for KNOB_QUIET_MS */
        int quiet = 0;
        while (quiet < KNOB_QUIET_MS || !la || !lb) {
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
            quiet = (a != la || b != lb) ? 0 : quiet + 1;
            la = a;
            lb = b;
            vTaskDelay(pdMS_TO_TICKS(1));
        }
        /* Still: sleep until a pin goes low. A pending notification from a racing interrupt returns at once. */
        gpio_intr_enable(PIN_KNOB_A);
        gpio_intr_enable(PIN_KNOB_B);
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}

esp_err_t knob_start(void)
{
    gpio_config_t g = {.pin_bit_mask = (1ULL << PIN_KNOB_A) | (1ULL << PIN_KNOB_B), .mode = GPIO_MODE_INPUT,
                       .pull_up_en = GPIO_PULLUP_ENABLE, .intr_type = GPIO_INTR_LOW_LEVEL};
    esp_err_t e = gpio_config(&g);
    if (e == ESP_OK) {
        e = gpio_install_isr_service(0);
        if (e == ESP_ERR_INVALID_STATE) e = ESP_OK;   /* already installed by another driver */
    }
    if (e == ESP_OK) {
        gpio_intr_disable(PIN_KNOB_A);   /* armed by the task once it has seen the knob at rest */
        gpio_intr_disable(PIN_KNOB_B);
        e = gpio_isr_handler_add(PIN_KNOB_A, knob_isr, NULL);
    }
    if (e == ESP_OK) e = gpio_isr_handler_add(PIN_KNOB_B, knob_isr, NULL);
    if (e != ESP_OK) {
        report_set(REPORT_KNOB, "FAILED %s", esp_err_to_name(e));
        return e;
    }
    report_set(REPORT_KNOB, "no pulses yet - turn the knob");
    xTaskCreate(knob_task, "knob", 3072, NULL, 5, &knob_th);
    return ESP_OK;
}

int knob_take_delta(void)
{
    return atomic_exchange(&delta, 0);   /* read and reset in one step so no pulse is lost */
}
