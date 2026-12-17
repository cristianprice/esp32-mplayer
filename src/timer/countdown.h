#pragma once
/*
 * Timer feature: one countdown timer, independent of the UI.
 *
 * The countdown runs on an esp_timer, so it keeps going while the timer screen is closed or the display
 * is off. When it reaches zero the state becomes COUNTDOWN_RINGING; the UI notices that (it polls) and
 * raises the alert, then calls countdown_dismiss(). Names use "countdown_" because ESP-IDF's legacy
 * timer-group driver already owns "timer_start", "timer_pause", ...
 *
 * All functions are safe to call from any task.
 */
#include <stdint.h>
#include "esp_err.h"

#define COUNTDOWN_MAX_S (24 * 3600 - 1)   /* longest duration: 23:59:59 */

typedef enum {
    COUNTDOWN_IDLE,      /* nothing set, or cancelled / dismissed */
    COUNTDOWN_RUNNING,   /* counting down */
    COUNTDOWN_PAUSED,    /* stopped part-way; countdown_resume() continues it */
    COUNTDOWN_RINGING,   /* reached zero, alert not dismissed yet */
} countdown_state_t;

/* Creates the underlying esp_timer. Call once at boot. */
esp_err_t countdown_init(void);

/* Starts (or restarts) a countdown of `seconds` (1..COUNTDOWN_MAX_S). */
esp_err_t countdown_start(uint32_t seconds);

/* Pauses a running countdown / resumes a paused one; ignored in other states. */
void countdown_pause(void);
void countdown_resume(void);

/* Stops the countdown, whatever its state, and goes back to idle. */
void countdown_cancel(void);

/* Acknowledges a ringing alert (back to idle); ignored in other states. */
void countdown_dismiss(void);

countdown_state_t countdown_state(void);

/* Milliseconds left (0 when idle or ringing) and the duration the countdown was started with. */
uint32_t countdown_remaining_ms(void);
uint32_t countdown_total_ms(void);
