/* Photo frame: slideshow of the JPEG files in /sdcard/pic. See ui_screens.h. */
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "esp_heap_caps.h"
#include "jpeg_decoder.h"
#include "library.h"

#define PIC_DIR        "/sdcard/pic"
#define MAX_PHOTOS     200
#define SLIDE_MS       6000      /* time each photo stays on screen */

static lv_obj_t *img, *info;     /* picture and the status/caption label */
static lv_timer_t *slide_timer;
static lv_obj_t *photo_scr;      /* screen owning the widgets above */
static lib_entry_t *files;       /* JPEG entries only, compacted at the front of the array */
static int n_files, cur = -1;

/* True for the formats the built-in decoder handles: JPEG */
static bool is_jpeg(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg"));
}

/* Two decoded pictures alternate so the one on screen stays valid while the next is decoded */
static lv_image_dsc_t dsc[2];
static int dsc_idx;

static void free_dsc(lv_image_dsc_t *d)
{
    heap_caps_free((void *)d->data);
    memset(d, 0, sizeof(*d));
}

/* Reads a whole file into PSRAM. Returns NULL on failure. */
static uint8_t *read_file(const char *path, uint32_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = n > 0 ? heap_caps_malloc(n, MALLOC_CAP_SPIRAM) : NULL;
    if (buf && fread(buf, 1, n, f) != (size_t)n) {
        heap_caps_free(buf);
        buf = NULL;
    }
    fclose(f);
    *size = n;
    return buf;
}

/* Decodes a JPEG file into an RGB565 image in PSRAM, downscaled by 1/2, 1/4 or 1/8 while decoding so big
 * photos need little memory (the result is at most about 720 px). Returns false on any failure. */
static bool decode(const char *path, lv_image_dsc_t *out)
{
    uint32_t size;
    uint8_t *jpg = read_file(path, &size);
    if (!jpg) return false;

    esp_jpeg_image_cfg_t cfg = {.indata = jpg, .indata_size = size, .out_format = JPEG_IMAGE_FORMAT_RGB565};
    esp_jpeg_image_output_t info;
    bool ok = false;
    if (esp_jpeg_get_image_info(&cfg, &info) == ESP_OK) {
        int shift = 0;
        while (shift < 3 && (info.width >> shift) > 720) shift++;
        cfg.out_scale = (esp_jpeg_image_scale_t)shift;
        uint32_t w = (info.width + (1u << shift) - 1) >> shift, h = (info.height + (1u << shift) - 1) >> shift;
        cfg.outbuf_size = w * h * 2;
        cfg.outbuf = heap_caps_malloc(cfg.outbuf_size, MALLOC_CAP_SPIRAM);
        if (cfg.outbuf && esp_jpeg_decode(&cfg, &info) == ESP_OK) {
            memset(out, 0, sizeof(*out));
            out->header.magic = LV_IMAGE_HEADER_MAGIC;
            out->header.cf = LV_COLOR_FORMAT_RGB565;
            out->header.w = info.width;
            out->header.h = info.height;
            out->header.stride = info.width * 2;
            out->data = cfg.outbuf;
            out->data_size = info.output_len;
            ok = true;
        } else {
            heap_caps_free(cfg.outbuf);
        }
    }
    heap_caps_free(jpg);
    return ok;
}

/* Shows photo number i (decoded from /sdcard/pic) */
static void show(int i)
{
    char path[128];
    snprintf(path, sizeof(path), PIC_DIR "/%s", files[i].name);
    int next_idx = dsc_idx ^ 1;
    free_dsc(&dsc[next_idx]);
    cur = i;
    if (decode(path, &dsc[next_idx])) {
        lv_image_set_src(img, &dsc[next_idx]);
        free_dsc(&dsc[dsc_idx]);   /* the previous picture is no longer on screen */
        dsc_idx = next_idx;
        lv_label_set_text(info, "");
    } else {
        lv_label_set_text_fmt(info, "Cannot decode\n%s", files[i].name);
    }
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
    lv_image_set_src(img, NULL);
    free_dsc(&dsc[0]);
    free_dsc(&dsc[1]);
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
