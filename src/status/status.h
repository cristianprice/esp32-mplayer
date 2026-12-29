#pragma once
/*
 * Status bar feature: small icons at the top of the round screen on every screen:
 *   - Bluetooth, only while headphones or a speaker are connected (left of the Wi-Fi icon)
 *   - network (Wi-Fi) state with signal strength
 *   - battery level on battery power, a charge symbol on USB power (level unreadable then)
 * Battery is measured with the ADC; Wi-Fi state is pushed in by the (future) network module.
 */
#include <stdbool.h>
#include "esp_err.h"
#include "lvgl.h"

/* Wi-Fi states shown by the network icon */
typedef enum {
    NET_OFF,            /* Wi-Fi not started: icon dimmed with a cross */
    NET_DISCONNECTED,   /* started but not connected: icon dimmed */
    NET_CONNECTED,      /* connected: icon coloured by signal strength */
} net_state_t;

/* Sets up the battery ADC and creates the icons on LVGL's top layer. Call once with the LVGL lock held,
 * after the first screen exists. */
esp_err_t status_init(void);

/* Called by the network module when the Wi-Fi state changes. rssi_dbm is only used when connected.
 * Safe to call from any task (it takes the LVGL lock itself). */
void status_set_network(net_state_t state, int rssi_dbm);

/* Registers what happens when the user taps the network icon (used to open the Wi-Fi screen). */
void status_on_network_tap(void (*handler)(void));

/* Called by the Bluetooth module when a sink (headphones, speaker) connects or disconnects: shows or hides
 * the Bluetooth icon. Safe to call from any task (it takes the LVGL lock itself). */
void status_set_bluetooth(bool connected);

/* Registers what happens when the user taps the Bluetooth icon (used to open the Bluetooth screen). */
void status_on_bluetooth_tap(void (*handler)(void));

/* Last measured battery level; -1 when unknown (USB powered or no valid ADC reading). */
int status_battery_percent(void);
