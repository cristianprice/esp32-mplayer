#pragma once
/*
 * Library feature: reads the contents of a folder on the SD card and classifies each entry,
 * so the UI can show a browsable list. (Playback itself comes in the audio/video phases.)
 */
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/* What kind of media a file is, decided from its extension */
typedef enum { MEDIA_OTHER, MEDIA_AUDIO, MEDIA_VIDEO, MEDIA_IMAGE } media_type_t;

typedef struct {
    char name[96];        /* file or folder name (long file names supported) */
    bool is_dir;
    media_type_t type;    /* MEDIA_OTHER for folders */
    uint32_t size;        /* bytes, 0 for folders */
} lib_entry_t;

/* Lists a folder: folders first, then files, each group sorted by name ignoring case.
 * Hidden entries (starting with '.') and the Windows "System Volume Information" folder are skipped.
 * At most max_entries are returned. The array is allocated in PSRAM; release it with library_free().
 * Returns ESP_OK and sets *out/*count, or an error if the folder cannot be opened. */
esp_err_t library_list(const char *path, int max_entries, lib_entry_t **out, int *count);

/* Frees an array returned by library_list(). */
void library_free(lib_entry_t *entries);
