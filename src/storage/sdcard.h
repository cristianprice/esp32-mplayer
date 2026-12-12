#pragma once
/*
 * Storage feature: TF (microSD) card on the 4-bit SDMMC interface, mounted as FAT at /sdcard.
 */
#include <stdint.h>
#include "esp_err.h"

/* Mounts the card at /sdcard, logs its name/size and lists the root folder. Fails if no card / not FAT. */
esp_err_t sdcard_init(void);

/* Reports the card's total and free space in bytes. Returns an error (outputs untouched) if no card is
 * mounted. Reading the free-cluster count scans the FAT, which can take a moment on big, fragmented cards,
 * so call it when a screen opens rather than in a loop. */
esp_err_t sdcard_get_space(uint64_t *total_bytes, uint64_t *free_bytes);
