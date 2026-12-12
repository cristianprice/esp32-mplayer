/* Photo frame: slideshow of the JPEG files in /sdcard/pic. See ui_screens.h. */
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "library.h"

#define PIC_DIR        "/sdcard/pic"
#define MAX_PHOTOS     200
#define SLIDE_MS       6000      /* time each photo stays on screen */

static lv_obj_t *img, *info;     /* picture and the status/caption label */
static lv_timer_t *slide_timer;
static lv_obj_t *photo_scr;      /* screen owning the widgets above */
static lib_entry_t *files;       /* JPEG entries only, compacted at the front of the array */
static int n_files, cur = -1;

/* True for the formats the built-in decoder (TJpgDec) handles: baseline JPEG */
static bool is_jpeg(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg"));
}

/* Shows photo number i. The "S:" LVGL drive maps to /sdcard/. */
static void show(int i)
{
    char path[128];
    snprintf(path, sizeof(path), "S:pic/%s", files[i].name);
    lv_image_set_src(img, path);
    lv_label_set_text(info, "");
    cur = i;
}

/* Advances to the next photo, wrapping around at the end */
static void next(void)
{
    if (n_files > 0) show((cur + 1) % n_files);
}

static void slide_cb(lv_timer_t *t)
{
    next();
}

/* Tap on the picture: next photo now, and restart the interval */
static void tap_cb(lv_event_t *e)
{
    next();
    if (slide_timer) lv_timer_reset(slide_timer);
}

static void deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != photo_scr) return;   /* stale screen deleted after reopening */
    if (slide_timer) lv_timer_delete(slide_timer);
    slide_timer = NULL;
    library_free(files);
    files = NULL;
    n_files = 0;
    cur = -1;
    img = info = NULL;
}

lv_obj_t *ui_photos_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    photo_scr = scr;
    lv_obj_add_event_cb(scr, deleted_cb, LV_EVENT_DELETE, NULL);

    /* Picture area covers the whole display; "contain" keeps the aspect ratio without cropping */
    img = lv_image_create(scr);
    lv_obj_set_size(img, 360, 360);
    lv_obj_center(img);
    lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_add_flag(img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(img, tap_cb, LV_EVENT_CLICKED, NULL);

    info = lv_label_create(scr);
    lv_obj_set_width(info, 240);
    lv_obj_set_style_text_align(info, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(info, LV_ALIGN_CENTER, 0, 0);

    /* Collect the JPEG files from the pic folder */
    lib_entry_t *all = NULL;
    int count = 0;
    if (library_list(PIC_DIR, MAX_PHOTOS, &all, &count) == ESP_OK) {
        int k = 0;
        for (int i = 0; i < count; i++) {
            if (!all[i].is_dir && is_jpeg(all[i].name)) all[k++] = all[i];
        }
        files = all;
        n_files = k;
    }

    if (n_files == 0) {
        lv_label_set_text(info, "No JPEG photos in /pic on the SD card");
    } else {
        show(0);
        slide_timer = lv_timer_create(slide_cb, SLIDE_MS, NULL);
    }

    ui_nav_add_back_button(scr);
    return scr;
}
