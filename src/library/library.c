/* Folder listing for the library browser. See library.h. */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "esp_heap_caps.h"
#include "library.h"

/* Extensions (lower case, without dot) recognised per media type */
static const char *const audio_ext[] = {"mp3", "ogg", "oga", "wav", "flac", "aac", "m4a", "opus", NULL};
static const char *const video_ext[] = {"avi", "mp4", "mov", "m4v", "mjpeg", "mjpg", NULL};
static const char *const image_ext[] = {"jpg", "jpeg", "png", "bmp", NULL};

/* True if ext (case-insensitive) is in the NULL-terminated list */
static bool in_list(const char *ext, const char *const *list)
{
    for (; *list; list++)
        if (!strcasecmp(ext, *list)) return true;
    return false;
}

/* Decides the media type from the part of the name after the last dot */
static media_type_t classify(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot || !dot[1]) return MEDIA_OTHER;
    if (in_list(dot + 1, audio_ext)) return MEDIA_AUDIO;
    if (in_list(dot + 1, video_ext)) return MEDIA_VIDEO;
    if (in_list(dot + 1, image_ext)) return MEDIA_IMAGE;
    return MEDIA_OTHER;
}

/* qsort order: folders before files, then name without regard to case */
static int compare(const void *pa, const void *pb)
{
    const lib_entry_t *a = pa, *b = pb;
    if (a->is_dir != b->is_dir) return a->is_dir ? -1 : 1;
    return strcasecmp(a->name, b->name);
}

esp_err_t library_list(const char *path, int max_entries, lib_entry_t **out, int *count)
{
    DIR *d = opendir(path);
    if (!d) return ESP_FAIL;
    /* Sized for the worst case up front; PSRAM has room and this avoids reallocations while reading */
    lib_entry_t *list = heap_caps_calloc(max_entries, sizeof(lib_entry_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!list) {
        closedir(d);
        return ESP_ERR_NO_MEM;
    }
    int n = 0;
    struct dirent *de;
    while (n < max_entries && (de = readdir(d))) {
        if (de->d_name[0] == '.' || !strcmp(de->d_name, "System Volume Information")) continue;
        lib_entry_t *e = &list[n];
        strlcpy(e->name, de->d_name, sizeof(e->name));
        char full[320];
        struct stat st = {0};
        snprintf(full, sizeof(full), "%s/%s", path, de->d_name);
        stat(full, &st);   /* FAT directory entries do not reliably tell file from folder, so ask stat */
        e->is_dir = S_ISDIR(st.st_mode);
        e->size = e->is_dir ? 0 : (uint32_t)st.st_size;
        e->type = e->is_dir ? MEDIA_OTHER : classify(e->name);
        n++;
    }
    closedir(d);
    qsort(list, n, sizeof(*list), compare);
    *out = list;
    *count = n;
    return ESP_OK;
}

void library_free(lib_entry_t *entries)
{
    heap_caps_free(entries);
}
