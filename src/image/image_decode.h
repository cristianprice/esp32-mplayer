/* Still-image decoding to RGB565 for the photo frame and cover art: PNG (through LVGL's bundled lodepng) and
 * uncompressed BMP. JPEG is not handled here: callers use esp_jpeg, which can downscale while decoding.
 *
 * The result is downscaled (never enlarged) to fit max_w x max_h with the aspect ratio kept, by averaging
 * the source pixels that fall into each output pixel; an LVGL image widget with LV_IMAGE_ALIGN_CONTAIN then
 * centres it with black bars. Transparent pixels are blended over black.
 *
 * Tasks: plain functions with no shared state; call them from any one task at a time per image (the photo
 * viewer calls them on the LVGL task, as it does esp_jpeg).
 * Memory: the output pixels, and lodepng's working buffers (about 8 bytes per source pixel for a PNG, see
 * image_decode.c), are in PSRAM. A PNG that would not fit in the free PSRAM is refused with IMAGE_ERR_TOO_BIG
 * before anything big is allocated. BMP is read row by row, so its size is not limited by memory. */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* A decoded picture: width * height native-endian RGB565 pixels, rows packed without padding (the layout of
 * LV_COLOR_FORMAT_RGB565). src_width / src_height are the size stored in the file; they are also filled in
 * when the decode fails after the header was read, so an error message can show them. */
typedef struct {
    uint16_t width, height;
    uint16_t *pixels;           /* heap_caps_malloc(PSRAM) on the device; free with image_free() */
    uint32_t src_width, src_height;
} image_rgb565_t;

typedef enum {
    IMAGE_OK = 0,
    IMAGE_ERR_FORMAT,           /* neither PNG nor BMP */
    IMAGE_ERR_CORRUPT,          /* truncated or damaged data */
    IMAGE_ERR_UNSUPPORTED,      /* valid but not handled: 16-bit-per-channel PNG, RLE/JPEG BMP */
    IMAGE_ERR_TOO_BIG,          /* too many pixels for the free PSRAM */
    IMAGE_ERR_NO_MEMORY,        /* an allocation failed anyway */
    IMAGE_ERR_IO,               /* the file cannot be opened or read */
} image_err_t;

/* Decodes a PNG or BMP held in memory (e.g. an ID3 attached picture). */
image_err_t image_decode_mem(const uint8_t *data, size_t size, unsigned max_w, unsigned max_h,
                             image_rgb565_t *out);

/* Decodes a PNG or BMP file. The header is checked before the file is loaded, so an oversized PNG is refused
 * without reading it; a BMP is streamed from the file. */
image_err_t image_decode_file(const char *path, unsigned max_w, unsigned max_h, image_rgb565_t *out);

/* Frees the pixels of a decoded picture and clears it (safe on a cleared or failed one). */
void image_free(image_rgb565_t *img);

/* Short English text for a status, for on-screen messages ("Image too large"). */
const char *image_err_text(image_err_t err);
