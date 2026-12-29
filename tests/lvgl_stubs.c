/* Stand-ins for the few LVGL functions that LVGL's bundled lodepng.c calls (allocation and draw buffers), so
 * the image host tests (tests/image_decode_test.c, tests/png_stream_test.c) can link the real lodepng.c
 * without the rest of LVGL. Built by tests/png_stream_test.sh. */
#include <stdlib.h>
#include <string.h>
#include "lvgl.h"
#include "src/core/lv_global.h"

lv_global_t lv_global;

void *lv_malloc(size_t size) { return malloc(size); }
void *lv_realloc(void *p, size_t size) { return realloc(p, size); }
void lv_free(void *p) { free(p); }
void *lv_memcpy(void *dst, const void *src, size_t len) { return memcpy(dst, src, len); }
void lv_memset(void *dst, uint8_t v, size_t len) { memset(dst, v, len); }

lv_draw_buf_t *lv_draw_buf_create_ex(const lv_draw_buf_handlers_t *handlers, uint32_t w, uint32_t h,
                                     lv_color_format_t cf, uint32_t stride)
{
    (void)handlers;
    lv_draw_buf_t *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->header.w = w;
    b->header.h = h;
    b->header.cf = cf;
    b->header.stride = stride;
    b->data_size = stride * h;
    b->data = b->unaligned_data = malloc(b->data_size);    /* not zeroed, so stale-data bugs show up */
    if (!b->data) {
        free(b);
        return NULL;
    }
    return b;
}

void lv_draw_buf_destroy(lv_draw_buf_t *b)
{
    if (!b) return;
    free(b->unaligned_data);
    free(b);
}

