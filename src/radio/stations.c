/* Radio station list on the SD card. See stations.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "stations.h"

#define MAX_STATIONS   100
#define MAX_FILE_BYTES (64 * 1024)   /* refuse anything bigger: it cannot be a hand-edited list */

static const char *TAG = "stations";

/* Written to STATIONS_FILE when it is missing. All checked to answer with a plain audio stream (no playlist,
 * no HLS); grouped by genre. */
static const station_t DEFAULTS[] = {
    {"SomaFM Groove Salad",    "Chill", "http://ice1.somafm.com/groovesalad-128-mp3"},
    {"SomaFM Drone Zone",      "Chill", "http://ice2.somafm.com/dronezone-128-aac"},
    {"SomaFM Lush",            "Chill", "http://ice1.somafm.com/lush-128-mp3"},
    {"SomaFM Deep Space One",  "Chill", "http://ice1.somafm.com/deepspaceone-128-mp3"},
    {"Radio Paradise Mellow",  "Chill", "http://stream.radioparadise.com/mellow-128"},
    {"181.FM Chilled Out",     "Chill", "http://listen.181fm.com/181-chilled_128k.mp3"},
    {"Lofi (laut.fm)",         "Chill", "http://stream.laut.fm/lofi"},
    {"Hirschmilch Chillout",   "Chill", "http://hirschmilch.de:7000/chillout.mp3"},
    {"Radio Paradise Rock",    "Rock",  "http://stream.radioparadise.com/rock-128"},
    {"RADIO BOB!",             "Rock",  "http://streams.radiobob.de/bob-live/mp3-192/streams.radiobob.de/"},
    {"RADIO BOB! Classic Rock","Rock",  "http://streams.radiobob.de/bob-classicrock/mp3-192/streams.radiobob.de/"},
    {"ROCK ANTENNE",           "Rock",  "http://stream.rockantenne.de/rockantenne/stream/mp3"},
    {"Rock FM Romania",        "Rock",  "https://live.rockfm.ro/rockfm.aacp"},
    {"Radio Guerrilla",        "Rock",  "https://live.guerrillaradio.ro:8443/guerrilla.aac"},
    {"Radio Paradise",         "Mix",   "http://stream.radioparadise.com/mp3-128"},
    {"FIP",                    "Mix",   "http://icecast.radiofrance.fr/fip-midfi.mp3"},
};
#define N_DEFAULTS (sizeof(DEFAULTS) / sizeof(DEFAULTS[0]))

/* Writes DEFAULTS as readable JSON, one station per line, so the file is easy to edit by hand */
static esp_err_t write_defaults(void)
{
    FILE *f = fopen(STATIONS_FILE, "w");
    if (!f) return ESP_FAIL;
    fputs("[\n", f);
    for (size_t i = 0; i < N_DEFAULTS; i++)
        fprintf(f, "  {\"name\": \"%s\", \"genre\": \"%s\", \"url\": \"%s\"}%s\n", DEFAULTS[i].name,
                DEFAULTS[i].genre, DEFAULTS[i].url, i + 1 < N_DEFAULTS ? "," : "");
    fputs("]\n", f);
    bool ok = !ferror(f);
    fclose(f);
    ESP_LOGI(TAG, "wrote default %s", STATIONS_FILE);
    return ok ? ESP_OK : ESP_FAIL;
}

/* Reads the whole file into a NUL-terminated heap buffer */
static char *read_file(void)
{
    FILE *f = fopen(STATIONS_FILE, "rb");
    if (!f) return NULL;
    char *text = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long size = ftell(f);
        rewind(f);
        if (size > 0 && size <= MAX_FILE_BYTES) {
            text = heap_caps_malloc(size + 1, MALLOC_CAP_SPIRAM);
            if (text && fread(text, 1, size, f) == (size_t)size) {
                text[size] = 0;
            } else {
                heap_caps_free(text);
                text = NULL;
            }
        }
    }
    fclose(f);
    return text;
}

/* Copies a string member into dst, or "" if the member is missing / not a string */
static void copy_str(char *dst, size_t n, const cJSON *obj, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    strlcpy(dst, cJSON_IsString(v) ? v->valuestring : "", n);
}

esp_err_t stations_load(station_t **out, int *count)
{
    *out = NULL;
    *count = 0;
    FILE *probe = fopen(STATIONS_FILE, "rb");
    if (probe) {
        fclose(probe);
    } else if (write_defaults() != ESP_OK) {
        return ESP_ERR_NOT_FOUND;   /* no SD card, or read-only */
    }

    char *text = read_file();
    if (!text) return ESP_FAIL;
    cJSON *root = cJSON_Parse(text);
    heap_caps_free(text);
    if (!cJSON_IsArray(root)) {
        ESP_LOGW(TAG, "%s is not a JSON array", STATIONS_FILE);
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    int n = cJSON_GetArraySize(root);
    if (n > MAX_STATIONS) n = MAX_STATIONS;
    station_t *list = calloc(n ? n : 1, sizeof(*list));
    if (!list) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    int kept = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, root) {
        if (kept >= n) break;
        station_t *st = &list[kept];
        copy_str(st->url, sizeof(st->url), item, "url");
        if (strncmp(st->url, "http://", 7) && strncmp(st->url, "https://", 8)) continue;   /* skip broken entries */
        copy_str(st->name, sizeof(st->name), item, "name");
        copy_str(st->genre, sizeof(st->genre), item, "genre");
        if (!st->name[0]) strlcpy(st->name, st->url, sizeof(st->name));
        kept++;
    }
    cJSON_Delete(root);
    *out = list;
    *count = kept;
    return ESP_OK;
}
