/* Countdown timer engine. See countdown.h. */
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "countdown.h"

/* The state is changed by the UI task and by the esp_timer task (when time is up), so every access
 * goes through this spinlock. The critical sections are tiny: a few assignments each. */
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static esp_timer_handle_t timer;
static countdown_state_t state = COUNTDOWN_IDLE;
static int64_t deadline_us;     /* RUNNING: esp_timer time at which the countdown reaches zero */
static uint32_t paused_ms;      /* PAUSED: time that was left when it was paused */
static uint32_t total_ms;       /* duration of the current countdown, for the progress arc */

/* esp_timer callback (esp_timer task): time is up. A cancel/pause racing with this callback has already
 * stopped the timer, so the state is only changed if the countdown is still running. */
static void expired_cb(void *arg)
{
    portENTER_CRITICAL(&lock);
    if (state == COUNTDOWN_RUNNING) state = COUNTDOWN_RINGING;
    portEXIT_CRITICAL(&lock);
}

esp_err_t countdown_init(void)
{
    const esp_timer_create_args_t args = {.callback = expired_cb, .name = "countdown"};
    return esp_timer_create(&args, &timer);
}

/* Arms the one-shot esp_timer for `ms` and records the deadline. esp_timer calls must not run inside a
 * critical section, so the timer is armed first and the state updated right after; `ms` is always at
 * least a second here, far longer than that gap. */
static void arm(uint32_t ms)
{
    esp_timer_stop(timer);   /* fails harmlessly if it was not armed */
    portENTER_CRITICAL(&lock);
    deadline_us = esp_timer_get_time() + (int64_t)ms * 1000;
    state = COUNTDOWN_RUNNING;
    portEXIT_CRITICAL(&lock);
    esp_timer_start_once(timer, (uint64_t)ms * 1000);
}

esp_err_t countdown_start(uint32_t seconds)
{
    if (!timer) return ESP_ERR_INVALID_STATE;
    if (!seconds || seconds > COUNTDOWN_MAX_S) return ESP_ERR_INVALID_ARG;
    total_ms = seconds * 1000;
    arm(total_ms);
    return ESP_OK;
}

void countdown_pause(void)
{
    if (countdown_state() != COUNTDOWN_RUNNING) return;
    esp_timer_stop(timer);
    portENTER_CRITICAL(&lock);
    if (state == COUNTDOWN_RUNNING) {   /* not expired in the meantime */
        int64_t left = deadline_us - esp_timer_get_time();
        paused_ms = left > 0 ? (uint32_t)(left / 1000) : 0;
        state = COUNTDOWN_PAUSED;
    }
    portEXIT_CRITICAL(&lock);
}

void countdown_resume(void)
{
    if (countdown_state() != COUNTDOWN_PAUSED) return;
    /* Paused in its last millisecond: ring straight away instead of arming a zero-length timer */
    if (paused_ms == 0) {
        portENTER_CRITICAL(&lock);
        state = COUNTDOWN_RINGING;
        portEXIT_CRITICAL(&lock);
        return;
    }
    arm(paused_ms);
}

void countdown_cancel(void)
{
    if (timer) esp_timer_stop(timer);
    portENTER_CRITICAL(&lock);
    state = COUNTDOWN_IDLE;
    portEXIT_CRITICAL(&lock);
}

void countdown_dismiss(void)
{
    portENTER_CRITICAL(&lock);
    if (state == COUNTDOWN_RINGING) state = COUNTDOWN_IDLE;
    portEXIT_CRITICAL(&lock);
}

countdown_state_t countdown_state(void)
{
    portENTER_CRITICAL(&lock);
    countdown_state_t s = state;
    portEXIT_CRITICAL(&lock);
    return s;
}

uint32_t countdown_remaining_ms(void)
{
    uint32_t ms = 0;
    portENTER_CRITICAL(&lock);
    if (state == COUNTDOWN_RUNNING) {
        int64_t left = deadline_us - esp_timer_get_time();
        ms = left > 0 ? (uint32_t)(left / 1000) : 0;
    } else if (state == COUNTDOWN_PAUSED) {
        ms = paused_ms;
    }
    portEXIT_CRITICAL(&lock);
    return ms;
}

uint32_t countdown_total_ms(void)
{
    return total_ms;
}
