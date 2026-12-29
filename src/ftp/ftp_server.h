#pragma once
/*
 * FTP feature: a small FTP server that gives access to the SD card (rooted at /sdcard) over Wi-Fi.
 * Meant for putting music, photos and videos on the card from a computer.
 *
 * SECURITY: by design decision the server is ANONYMOUS and allows read and write. Anyone on the same
 * network can change the card. It is therefore off by default and only runs while the user switches it on.
 *
 * Supported: passive and active transfers, list, download, upload, delete, rename, make/remove folder.
 * Up to FTP_MAX_CLIENTS connections at once (file managers open several).
 *
 * The on/off choice is saved (settings: ftp_enabled) and restored at boot. While it is on, the server starts
 * whenever Wi-Fi gets an IP address and stops when Wi-Fi disconnects. Files the player has open (see
 * storage/file_busy.h) cannot be deleted, renamed or overwritten: those commands answer 450.
 *
 * Tasks: one listener task plus one task per client, all at priority 3 (below audio and video). Transfer
 * buffers (32 KB per client) are in PSRAM.
 */
#include <stdbool.h>
#include "esp_err.h"

#define FTP_MAX_CLIENTS 3

/* Restores the saved on/off choice and follows Wi-Fi connect/disconnect from now on. Call once, after
 * settings_init() and net_init() (it registers on the default event loop that net_init() creates). */
esp_err_t ftp_init(void);

/* Saves the user's choice and starts/stops the server accordingly (asynchronously, within a few ms; if Wi-Fi
 * is down it starts when Wi-Fi connects). Safe from any task. */
void ftp_set_enabled(bool on);

/* The saved choice (what the switch shows), whether or not the server is actually running. */
bool ftp_enabled(void);

/* Low level, used by ftp_init()'s logic; the UI should use ftp_set_enabled().
 * Starts listening on port 21 (needs the network to be up). Does nothing if already running.
 * Returns ESP_ERR_INVALID_STATE if called within a second after ftp_stop(); try again shortly. */
esp_err_t ftp_start(void);

/* Stops listening; client connections close within about a second, and an unfinished upload is deleted.
 * Does nothing if not running. */
void ftp_stop(void);

/* True while the server is listening. */
bool ftp_running(void);
