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
 */
#include <stdbool.h>
#include "esp_err.h"

#define FTP_MAX_CLIENTS 3

/* Starts listening on port 21 (needs the network to be up). Does nothing if already running.
 * Returns ESP_ERR_INVALID_STATE if called within a second after ftp_stop(); try again shortly. */
esp_err_t ftp_start(void);

/* Stops listening and closes all client connections. Does nothing if not running. */
void ftp_stop(void);

/* True while the server is listening. */
bool ftp_running(void);
