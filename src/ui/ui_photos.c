/* Photos: a list of the JPEG, PNG and BMP files in /sdcard/pic, and a viewer / slideshow. See ui_screens.h.
 * JPEGs are decoded with esp_jpeg, PNG and BMP with src/image/image_decode.c. Everything runs on the LVGL
 * task (decoding is synchronous in show()); decoded pictures are in PSRAM. */
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "ui_screens.h"
#include "ui_nav.h"
#include "ui_theme.h"
#include "esp_heap_caps.h"
#include "jpeg_decoder.h"
#include "image_decode.h"
#include "library.h"

#define PIC_DIR        "/sdcard/pic"
#define MAX_PHOTOS     200
#define SLIDE_MS       6000      /* time each photo stays on screen */
#define VIEW_EDGE      360       /* PNG/BMP are downscaled to fit the round display */

static lv_obj_t *img, *info, *caption;     /* picture and the status/caption label */
static lv_timer_t *slide_timer;
static lv_obj_t *photo_scr;      /* screen owning the widgets above */
static lib_entry_t *files;       /* picture entries only, compacted at the front of the array */
static int n_files, cur = -1;

/* Handed from the list screen to the viewer: first photo to show, and whether to advance automatically */
static int start_idx;
static bool start_slideshow;

/* True for the file names listed: JPEG, PNG and BMP. The decoder is then chosen by the file's first bytes,
 * so a mislabelled file still opens. */
static bool is_picture(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg") || !strcasecmp(dot, ".png") ||
                   !strcasecmp(dot, ".bmp"));
}

/* (Re)reads /sdcard/pic into files[]/n_files, keeping only pictures. The array is shared by the list and the
 * viewer and is replaced on each load (screens are built before the old one is deleted, so it is not freed
 * on screen delete). */
static void load_files(void)
{
    library_free(files);
    files = NULL;
    n_files = 0;
    lib_entry_t *all = NULL;
    int count = 0;
    if (library_list(PIC_DIR, MAX_PHOTOS, &all, &count) != ESP_OK) return;
    int k = 0;
    for (int i = 0; i < count; i++) {
        if (!all[i].is_dir && is_picture(all[i].name)) all[k++] = all[i];
    }
    files = all;
    n_files = k;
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
static bool decode_jpeg(const char *path, lv_image_dsc_t *out)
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

/* Decodes a JPEG, PNG or BMP file (told apart by its first bytes) into an RGB565 image in PSRAM.
 * On failure writes a reason for the screen into msg and returns false. */
static bool decode(const char *path, lv_image_dsc_t *out, char *msg, size_t msg_size)
{
    uint8_t magic[2] = {0};
    FILE *f = fopen(path, "rb");
    if (f) {
        if (fread(magic, 1, sizeof(magic), f) != sizeof(magic)) magic[0] = 0;
        fclose(f);
    }
    if (magic[0] == 0xff && magic[1] == 0xd8) {
        if (decode_jpeg(path, out)) return true;
        snprintf(msg, msg_size, "Cannot decode");
        return false;
    }

    image_rgb565_t pic;
    image_err_t err = image_decode_file(path, VIEW_EDGE, VIEW_EDGE, &pic);
    if (err != IMAGE_OK) {
        if (err == IMAGE_ERR_TOO_BIG)
            snprintf(msg, msg_size, "%s (%lux%lu)", image_err_text(err), (unsigned long)pic.src_width,
                     (unsigned long)pic.src_height);
        else
            snprintf(msg, msg_size, "%s", image_err_text(err));
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->header.magic = LV_IMAGE_HEADER_MAGIC;
    out->header.cf = LV_COLOR_FORMAT_RGB565;
    out->header.w = pic.width;
    out->header.h = pic.height;
    out->header.stride = pic.width * 2;
    out->data = (const uint8_t *)pic.pixels;      /* freed by free_dsc() with heap_caps_free(), like JPEGs */
    out->data_size = (uint32_t)pic.width * pic.height * 2;
    return true;
}

/* Shows photo number i (decoded from /sdcard/pic). If it cannot be decoded, the screen is cleared and the
 * reason shown, so a slideshow does not leave the previous photo up under a misleading caption. */
static void show(int i)
{
    char path[128], msg[64];
    snprintf(path, sizeof(path), PIC_DIR "/%s", files[i].name);
    int next_idx = dsc_idx ^ 1;
    free_dsc(&dsc[next_idx]);
    cur = i;
    if (decode(path, &dsc[next_idx], msg, sizeof(msg))) {
        lv_image_set_src(img, &dsc[next_idx]);
        free_dsc(&dsc[dsc_idx]);   /* the previous picture is no longer on screen */
        dsc_idx = next_idx;
        lv_label_set_text(info, "");
    } else {
        lv_image_set_src(img, NULL);
        free_dsc(&dsc[dsc_idx]);
        lv_label_set_text_fmt(info, "%s\n%s", msg, files[i].name);
    }
}

/* Shows "n / total" above the picture */
static void update_caption(void)
{
    if (caption && n_files > 0) lv_label_set_text_fmt(caption, "%d / %d", cur + 1, n_files);
}

/* Advances to the next photo, wrapping around at the end */
static void step(int dir)
{
    if (n_files == 0) return;
    show((cur + dir + n_files) % n_files);
    update_caption();
}

static void next(void)
{
    step(1);
}

static void slide_cb(lv_timer_t *t)
{
    next();
}

/* Manual navigation (arrow buttons, tap on the picture, knob): the direction is passed as user data.
 * The slideshow interval restarts so the chosen photo stays for a full period. */
static void nav_cb(lv_event_t *e)
{
    step((int)(intptr_t)lv_event_get_user_data(e));
    if (slide_timer) lv_timer_reset(slide_timer);
}

static void deleted_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) != photo_scr) return;   /* stale screen deleted after reopening */
    if (slide_timer) lv_timer_delete(slide_timer);
    slide_timer = NULL;
    cur = -1;
    lv_image_set_src(img, NULL);
    free_dsc(&dsc[0]);
    free_dsc(&dsc[1]);
    img = info = caption = NULL;
}

lv_obj_t *ui_photo_view_create(void)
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
    lv_obj_add_event_cb(img, nav_cb, LV_EVENT_CLICKED, (void *)1);

    info = lv_label_create(scr);
    lv_obj_set_width(info, 240);
    lv_obj_set_style_text_align(info, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(info, LV_ALIGN_CENTER, 0, 0);

    load_files();
    if (n_files == 0) {
        lv_label_set_text(info, "No photos in /pic on the SD card");
    } else {
        show(start_idx < n_files ? start_idx : 0);
        if (start_slideshow) slide_timer = lv_timer_create(slide_cb, SLIDE_MS, NULL);
    }

    /* "n / total" at the top, previous / next arrows at the sides. The knob moves between these buttons
     * and the back button; pressing is by touch. */
    caption = lv_label_create(scr);
    lv_obj_align(caption, LV_ALIGN_TOP_MID, 0, 14);
    lv_obj_set_style_bg_color(caption, THEME_BG, 0);
    lv_obj_set_style_bg_opa(caption, LV_OPA_60, 0);

    static const struct { const char *sym; lv_align_t al; int dir; } arrows[] = {
        {LV_SYMBOL_LEFT, LV_ALIGN_LEFT_MID, -1}, {LV_SYMBOL_RIGHT, LV_ALIGN_RIGHT_MID, 1}};
    for (int i = 0; i < 2; i++) {
        lv_obj_t *b = lv_button_create(scr);
        lv_obj_set_size(b, 48, 48);
        lv_obj_align(b, arrows[i].al, i ? -6 : 6, 0);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
        theme_button(b);
        lv_obj_set_style_bg_color(b, THEME_BG, 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_50, 0);   /* semi-transparent so the photo stays visible */
        lv_obj_t *l = lv_label_create(b);
        lv_label_set_text(l, arrows[i].sym);
        lv_obj_center(l);
        lv_obj_add_event_cb(b, nav_cb, LV_EVENT_CLICKED, (void *)(intptr_t)arrows[i].dir);
    }
    update_caption();

    ui_nav_add_back_button_to(scr, SCREEN_PHOTOS);   /* back to the list */
    return scr;
}

/* ---------------------------------------------------------------- photo list screen */

/* Tap on a list entry: user data is the photo index, or -1 for the slideshow */
static void pick_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    start_slideshow = idx < 0;
    start_idx = idx < 0 ? 0 : idx;
    ui_nav_open(SCREEN_PHOTO_VIEW);
}


lv_obj_t *ui_photos_create(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    theme_screen(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(scr);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(title, THEME_ACCENT, 0);
    lv_label_set_text(title, "Photos");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 30);

    lv_obj_t *list = lv_list_create(scr);
    lv_obj_set_size(list, 250, 190);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 80);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_row(list, 6, 0);

    load_files();
    lv_group_t *g = lv_group_get_default();
    if (n_files == 0) {
        lv_obj_t *l = lv_label_create(scr);
        lv_obj_set_width(l, 240);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(l, "No photos in /pic on the SD card");
        lv_obj_align(l, LV_ALIGN_CENTER, 0, 0);
    } else {
        lv_obj_t *show_all = lv_list_add_button(list, LV_SYMBOL_PLAY, "Slideshow");
        theme_button(show_all);
        lv_obj_set_style_radius(show_all, 12, 0);
        lv_obj_add_event_cb(show_all, pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)-1);
        lv_group_add_obj(g, show_all);
        for (int i = 0; i < n_files; i++) {
            lv_obj_t *b = lv_list_add_button(list, LV_SYMBOL_IMAGE, files[i].name);
            theme_button(b);
            lv_obj_set_style_radius(b, 12, 0);
            lv_obj_add_event_cb(b, pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
            lv_group_add_obj(g, b);
        }
        lv_group_focus_obj(lv_obj_get_child(list, 0));
    }

    ui_nav_add_back_button(scr);
    return scr;
}
