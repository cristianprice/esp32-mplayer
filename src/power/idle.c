/* Screen dim / off on inactivity. See idle.h. All functions run in the LVGL task. */
#include "idle.h"
#include "display.h"
#include "settings.h"
#include "power.h"

#define DIM_PERCENT      8    /* backlight level while dimmed */
#define DIM_BEFORE_OFF_S 10   /* seconds spent dimmed before the screen turns fully off */
#define OFF_POLL_MS      150  /* input polling period while the screen is off (normally ~30 ms) */

typedef enum { SCREEN_ON, SCREEN_DIM, SCREEN_OFF } screen_state_t;

static screen_state_t state = SCREEN_ON;
static lv_display_t *display;

/* Transparent full-screen object on LVGL's top layer. It is made visible when the screen turns off so that
 * the wake-up touch lands on it instead of on a real control underneath. */
static lv_obj_t *shield;

/* Screen off: the display refresh timer is paused and touch/knob are polled less often, so the LVGL task sleeps
 * for long stretches and the chip can light-sleep in between (see power.h). Screen on: normal rates again. */
static void set_low_rate(bool low)
{
    lv_timer_t *refr = lv_display_get_refr_timer(display);
    if (refr) {
        if (low) lv_timer_pause(refr);
        else lv_timer_resume(refr);
    }
    for (lv_indev_t *in = lv_indev_get_next(NULL); in; in = lv_indev_get_next(in)) {
        lv_timer_t *t = lv_indev_get_read_timer(in);
        if (!t) continue;
        lv_timer_set_period(t, low ? OFF_POLL_MS : LV_DEF_REFR_PERIOD);   /* LVGL's default read period */
    }
}

/* Applies a state change (ignored if already in that state) */
static void set_state(screen_state_t s)
{
    if (s == state) return;
    const settings_t *st = settings_get();
    switch (s) {
    case SCREEN_ON:
        power_activity(POWER_ACT_SCREEN, true);
        set_low_rate(false);
        display_power(true);
        backlight_set(st->brightness);
        lv_display_enable_invalidation(display, true);   /* let LVGL draw again... */
        lv_obj_invalidate(lv_screen_active());           /* ...and redraw everything, as the panel RAM may be stale */
        break;
    case SCREEN_DIM:
        backlight_set(DIM_PERCENT);
        break;
    case SCREEN_OFF:
        backlight_set(0);
        display_power(false);
        lv_display_enable_invalidation(display, false);  /* stop rendering while nobody can see it */
        lv_obj_remove_flag(shield, LV_OBJ_FLAG_HIDDEN);  /* arm the wake-up touch shield */
        set_low_rate(true);
        power_activity(POWER_ACT_SCREEN, false);         /* light sleep allowed if nothing else is active */
        break;
    }
    state = s;
}

/* The shield stays visible until the finger that woke the screen is lifted, then gets out of the way */
static void shield_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        set_state(SCREEN_ON);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        lv_obj_add_flag(shield, LV_OBJ_FLAG_HIDDEN);
    }
}

/* Runs every 200 ms and compares the time since the last touch/knob activity with the timeout */
static void tick_cb(lv_timer_t *t)
{
    uint32_t timeout_ms = settings_get()->screen_timeout_s * 1000U;
    uint32_t idle = lv_display_get_inactive_time(display);
    /* "Never" or fresh activity: make sure the screen is on */
    if (timeout_ms == 0 || idle < 300) {
        set_state(SCREEN_ON);
        return;
    }
    if (idle >= timeout_ms + DIM_BEFORE_OFF_S * 1000U) set_state(SCREEN_OFF);
    else if (idle >= timeout_ms) set_state(SCREEN_DIM);
}

void idle_init(lv_display_t *disp)
{
    display = disp;
    power_activity(POWER_ACT_SCREEN, true);   /* starts in SCREEN_ON */
    shield = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(shield);                       /* invisible: no background or border */
    lv_obj_set_size(shield, LV_PCT(100), LV_PCT(100));
    lv_obj_add_flag(shield, LV_OBJ_FLAG_HIDDEN | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(shield, shield_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(shield, shield_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(shield, shield_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_timer_create(tick_cb, 200, NULL);
}

void idle_settings_changed(void)
{
    lv_display_trigger_activity(display);
}

void idle_knob_activity(void)
{
    idle_wake();
}

void idle_wake(void)
{
    if (!display) return;
    lv_display_trigger_activity(display);
    if (state == SCREEN_OFF) lv_obj_add_flag(shield, LV_OBJ_FLAG_HIDDEN);
    set_state(SCREEN_ON);
}
