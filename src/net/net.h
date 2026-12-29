#pragma once
/*
 * Network feature: Wi-Fi station (client) manager.
 * Starts Wi-Fi, reconnects to the last saved network automatically (the ESP-IDF Wi-Fi driver keeps the
 * credentials in NVS), scans for networks, connects to a chosen one, and keeps the status-bar icon updated.
 * Everything here is safe to call from any task except net_scan(), which blocks for a few seconds.
 */
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/* One network found by a scan */
typedef struct {
    char ssid[33];   /* network name, never empty (hidden networks are skipped) */
    int8_t rssi;     /* signal strength in dBm, higher (closer to 0) is better */
    bool secure;     /* true if a password is needed */
} net_ap_t;

/* Initialises the network stack and Wi-Fi, then connects to the saved network if there is one.
 * Needs NVS (settings_init) and the LVGL UI (status icon) to be up. */
esp_err_t net_init(void);

/* Scans for networks and fills out[] (strongest first, duplicates removed). Returns how many were found.
 * Blocks for about 2-4 seconds, so never call it from the LVGL task. */
int net_scan(net_ap_t *out, int max);

/* Starts connecting to a network and saves it for the next boot. pass may be "" for open networks.
 * Returns immediately; follow progress with net_status_text() / the status icon. */
esp_err_t net_connect(const char *ssid, const char *pass);

/* Human-readable one-line status: "Connected: name", "Connecting...", "Not connected". */
const char *net_status_text(void);

/* IP address as text while connected, otherwise "". */
const char *net_ip(void);

/* True while a connection attempt (including its automatic retries) is in progress. net_connect() sets it
 * before returning, so "connected and not connecting" means the requested network has been joined. */
bool net_connecting(void);

/* True while the station has an IP address. */
bool net_connected(void);
