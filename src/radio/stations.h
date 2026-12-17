#pragma once
/*
 * Radio station list, kept on the SD card as /sdcard/radio.json so it can be edited over FTP:
 *
 *   [
 *     {"name": "Radio Paradise", "genre": "Mix", "url": "http://stream.radioparadise.com/mp3-128"},
 *     ...
 *   ]
 *
 * "genre" is optional and only groups the list on screen. URLs must point at the audio stream itself
 * (MP3, AAC/HE-AAC, Ogg or FLAC over HTTP/HTTPS), not at a .pls/.m3u playlist or an HLS (.m3u8) stream.
 * If the file does not exist, a default list is written on first use.
 */

#include "esp_err.h"

#define STATIONS_FILE "/sdcard/radio.json"

typedef struct {
    char name[48];
    char genre[24];
    char url[256];
} station_t;

/* Reads the station list (creating the default file first if there is none). On success *out is a
 * heap array of *count stations, to be released with free(). */
esp_err_t stations_load(station_t **out, int *count);
