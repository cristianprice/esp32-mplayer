#pragma once
/*
 * Power management: CPU frequency scaling and automatic light sleep (ESP-IDF esp_pm).
 *
 * With power management on, the CPU runs at the maximum clock whenever any task is busy and drops to the
 * minimum clock when all tasks are waiting (the RTOS takes a "CPU max" lock while running). The mode sets
 * these two clocks and whether light sleep is allowed:
 *
 *   Auto         80..320 MHz, light sleep when allowed
 *   Power saver  40..160 MHz (320 while a video plays or the network is busy), light sleep when allowed
 *   Performance  fixed 320 MHz, never sleeps
 *
 * Light sleep (CPU and most clocks stopped between events) is only allowed while nothing below is active:
 * the screen is on, audio is loaded, a video plays, or the network is busy (FTP / Wi-Fi scan). In practice it
 * happens with the screen off and nothing playing. A touch (CST816 INT) or a knob turn wakes the chip.
 * While USB is connected the USB-Serial-JTAG driver blocks light sleep so the console and flashing work.
 */
#include <stdbool.h>
#include "esp_err.h"

typedef enum { POWER_AUTO, POWER_SAVER, POWER_PERFORMANCE, POWER_MODE_COUNT } power_mode_t;

/* Things that need the chip awake (and, for some, a faster clock). */
typedef enum {
    POWER_ACT_SCREEN,   /* display on or dimmed: LVGL refreshes and polls input */
    POWER_ACT_AUDIO,    /* a track is loading, playing or paused (I2S running) */
    POWER_ACT_VIDEO,    /* video playback: needs the full clock */
    POWER_ACT_NET,      /* FTP server running or Wi-Fi scan in progress */
    POWER_ACT_BT,       /* Bluetooth stack running: the controller cannot sleep with the chip */
    POWER_ACT_PORTAL,   /* Wi-Fi setup access point up: phones must be able to reach it */
    POWER_ACT_COUNT
} power_activity_t;

/* Applies the saved mode and enables the touch/knob wake-up pins. Call after settings_init() and the
 * touch/knob drivers. Without CONFIG_PM_ENABLE everything here is a harmless no-op. */
esp_err_t power_init(void);

/* Changes and saves the mode. */
void power_set_mode(power_mode_t mode);
power_mode_t power_mode(void);

/* Short display name of a mode ("Auto", "Saver", "Performance"). */
const char *power_mode_name(power_mode_t mode);

/* Marks an activity as started (true) or finished (false). Safe from any task; repeated calls are fine. */
void power_activity(power_activity_t act, bool active);
