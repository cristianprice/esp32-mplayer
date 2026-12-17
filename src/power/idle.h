#pragma once
/*
 * Power feature: screen dim / screen-off on inactivity.
 * After the configured timeout without touch or knob input the backlight dims, ten seconds later the
 * backlight and panel are switched off. Any touch or knob turn wakes the screen. The touch that wakes
 * it is swallowed so it does not press a control by accident.
 */
#include "lvgl.h"

/* Creates the inactivity timer and the wake-up touch shield. Call once, with the LVGL lock held. */
void idle_init(lv_display_t *disp);

/* Call after the timeout setting changed: counts as user activity so the new value starts fresh. */
void idle_settings_changed(void);

/* Wake immediately on a knob turn, even when playback consumes the detent. */
void idle_knob_activity(void);

/* Turns the screen on and counts as user activity, e.g. when the timer alarm goes off. */
void idle_wake(void);
