/* Library screen: browse the SD card and open playable tracks. See ui_screens.h. */
#include <stdio.h>
#include <string.h>
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "library.h"
#include "audio.h"
#include "video.h"

#define SD_ROOT      "/sdcard"
#define MAX_SHOWN    150    /* creating many LVGL buttons is slow; very large folders are cut at this */

/* Remembered between visits so the user returns to the folder they left */
static char cur[256] = SD_ROOT;

/* Entries of the folder currently shown (owned here, freed when changing folder or leaving) */
static lib_entry_t *entries;
static int n_entries;

static lv_obj_t *list;
static lv_obj_t *path_label;    /* current folder, shown at the top */
static lv_obj_t *lib_scr;       /* the screen owning the widgets above */

static void populate(void);

/* Icon for each kind of entry */
static const char *icon_for(const lib_entry_t *e)
{
    if (e->is_dir) return LV_SYMBOL_DIRECTORY;
    switch (e->type) {
    case MEDIA_AUDIO: return LV_SYMBOL_AUDIO;
    case MEDIA_VIDEO: return LV_SYMBOL_VIDEO;
    case MEDIA_IMAGE: return LV_SYMBOL_IMAGE;
    default: return LV_SYMBOL_FILE;
    }
}

/* Goes one folder up, but never above the SD card root */
static void go_up(void)
{
    char *slash = strrchr(cur, '/');
    if (slash && slash > cur && strcmp(cur, SD_ROOT)) *slash = 0;
    if (strlen(cur) < strlen(SD_ROOT)) strcpy(cur, SD_ROOT);
}

/* Tap on an entry. user_data: index into entries[], or -1 for the ".." entry. */
static void entry_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0) {
        go_up();
        populate();
    } else if (entries[idx].is_dir) {
        size_t len = strlen(cur);
        snprintf(cur + len, sizeof(cur) - len, "/%s", entries[idx].name);
        populate();
    } else if (audio_is_supported(entries[idx].name)) {
        /* Playable audio: start it (the rest of this folder is queued after it) and show Now Playing */
        char path[sizeof(cur) + sizeof(entries[idx].name)];
        snprintf(path, sizeof(path), "%s/%s", cur, entries[idx].name);
        if (ui_player_open(path) != ESP_OK) lv_label_set_text(path_label, "Audio unavailable");
    } else if (video_is_supported(entries[idx].name)) {
        /* MJPEG video: full-screen player, whose Back returns here */
        char path[sizeof(cur) + sizeof(entries[idx].name)];
        snprintf(path, sizeof(path), "%s/%s", cur, entries[idx].name);
        ui_video_open(path, SCREEN_LIBRARY);
    } else {
        lv_label_set_text_fmt(path_label, "%s\n%lu KB", entries[idx].name, (unsigned long)(entries[idx].size / 1024));
    }
}

/* (Re)reads the current folder and fills the list */
static void populate(void)
{
    if (entries) library_free(entries);
    entries = NULL;
    n_entries = 0;
    /* If the remembered folder no longer exists (card changed, folder deleted), fall back to the root */
    if (library_list(cur, MAX_SHOWN, &entries, &n_entries) != ESP_OK) {
        strcpy(cur, SD_ROOT);
        if (library_list(cur, MAX_SHOWN, &entries, &n_entries) != ESP_OK) {
            lv_label_set_text(path_label, "No SD card");
            lv_obj_clean(list);
            return;
        }
    }
    /* Show the path without the "/sdcard" prefix; the root is shown as "/" */
    lv_label_set_text(path_label, cur[sizeof(SD_ROOT) - 1] ? cur + sizeof(SD_ROOT) - 1 : "/");

    lv_obj_clean(list);
    lv_group_t *g = lv_group_get_default();
    if (strcmp(cur, SD_ROOT)) {
        lv_obj_t *up = lv_list_add_button(list, LV_SYMBOL_LEFT, "..");
        theme_button(up);
        lv_obj_add_event_cb(up, entry_cb, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
        lv_group_add_obj(g, up);
    }
    for (int i = 0; i < n_entries; i++) {
        lv_obj_t *b = lv_list_add_button(list, icon_for(&entries[i]), entries[i].name);
        theme_button(b);
        lv_obj_set_style_radius(b, 12, 0);
        lv_obj_add_event_cb(b, entry_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_group_add_obj(g, b);
    }
    lv_obj_t *first = lv_obj_get_child(list, 0);
    if (first) lv_group_focus_obj(first);
}

/* Screen deleted: free the entry array and forget the widgets */
static void deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != lib_scr) return;   /* ignore a stale screen deleted after reopening */
    if (entries) library_free(entries);
    entries = NULL;
    list = NULL;
    path_label = NULL;
}

/* "Now Playing" shortcut button, shown while a track is loaded */
static void player_cb(lv_event_t *e)
{
    ui_nav_open(SCREEN_PLAYER);
}

lv_obj_t *ui_library_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lib_scr = scr;
    lv_obj_add_event_cb(scr, deleted_cb, LV_EVENT_DELETE, NULL);

    /* Current folder (or file details) at the top, where the round screen is wide enough */
    path_label = lv_label_create(scr);
    lv_obj_set_width(path_label, 220);
    lv_obj_set_style_text_align(path_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(path_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_color(path_label, THEME_DIM, 0);
    lv_obj_align(path_label, LV_ALIGN_TOP_MID, 0, 36);

    list = lv_list_create(scr);
    lv_obj_set_size(list, 250, 190);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 80);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_row(list, 6, 0);

    ui_nav_add_back_button(scr);
    if (ui_player_has_track()) {
        lv_obj_t *button = lv_button_create(scr);
        theme_button(button);
        lv_obj_set_size(button, 44, 38);
        lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
        lv_obj_align(button, LV_ALIGN_BOTTOM_MID, 72, -27);
        lv_obj_t *label = lv_label_create(button);
        lv_label_set_text(label, LV_SYMBOL_AUDIO);
        lv_obj_center(label);
        lv_obj_add_event_cb(button, player_cb, LV_EVENT_CLICKED, NULL);
    }
    populate();
    return scr;
}
