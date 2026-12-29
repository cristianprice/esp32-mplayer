#pragma once
/*
 * Captive-portal Wi-Fi provisioning ("Set up from phone").
 *
 * portal_start() scans for networks, then switches Wi-Fi to AP+STA and raises an open access point named
 * "mplayer-XXXX" (last two bytes of the AP MAC). A tiny DNS server answers every name with the AP address
 * and a small HTTP server serves one setup page, so phones open it on their own (captive-portal detection).
 * The page lists the networks found, takes a password and hands both to net_connect(), which saves them
 * the same way as the on-device keyboard. On success the portal closes itself after a few seconds; on
 * failure it stays up so the phone can try again. Everything (AP, DNS, HTTP, AP+STA mode) exists only
 * while the portal runs.
 *
 * One background task owns the whole lifetime; the functions below only set flags or read state, so they
 * are safe from any task (including the LVGL task) and never block.
 */
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

typedef enum {
    PORTAL_OFF,          /* never started, or cancelled */
    PORTAL_STARTING,     /* scanning and raising the access point */
    PORTAL_WAITING,      /* access point up, waiting for the phone to send a network */
    PORTAL_CONNECTING,   /* trying the network sent by the phone */
    PORTAL_CONNECTED,    /* joined it: the portal closes a few seconds later */
    PORTAL_FAILED,       /* could not join it; the portal stays up for another try */
    PORTAL_TIMEOUT,      /* closed because no phone joined for a long time */
    PORTAL_ERROR,        /* could not start (Wi-Fi not running, out of memory, ...) */
} portal_state_t;

/* Starts the portal in the background. Returns ESP_OK if it is starting or already running, or
 * ESP_ERR_INVALID_STATE while a previous run is still shutting down (try again a moment later). */
esp_err_t portal_start(void);

/* Asks the portal to close (AP, DNS and HTTP server are stopped by its task shortly after). The state
 * becomes PORTAL_OFF unless it already ended as connected / timed out / failed to start. */
void portal_stop(void);

/* True from portal_start() until the portal task has released everything. */
bool portal_running(void);

/* Current step, see portal_state_t. Keeps its last value after the portal has closed. */
portal_state_t portal_state(void);

/* Access point name ("mplayer-1A2B") and the setup page address ("192.168.4.1"); "" before the first start. */
const char *portal_ap_name(void);
const char *portal_ap_ip(void);

/* Number of phones/computers currently joined to the access point. */
int portal_clients(void);

/* Copies the name of the network sent by the phone (the one being tried or joined) into out. */
void portal_target(char *out, size_t outmax);
