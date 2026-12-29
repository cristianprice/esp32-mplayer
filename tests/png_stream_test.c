/* Host test for src/image/png_stream.c (and its use in image_decode.c). Run through tests/png_stream_test.sh,
 * which makes the files (tests/gen_png_cases.py and ffmpeg) and builds this with ASan/UBSan.
 *
 * Usage: png_stream_test DIR
 *   DIR/cases.txt    hand-built files: "NAME W H ok|bad"; ok files have NAME.rgb (expected R,G,B, blended)
 *   DIR/ffcases.txt  ffmpeg-made files: "NAME W H rgb|rgba|rgba64"; the reference NAME.<kind> is ffmpeg's own
 *                    decode, blended over black here (rgba64 = 16-bit little-endian RGBA, its high bytes are
 *                    used; only for 16-bit files: ffmpeg's 8-bit -> 16-bit conversion of palettes is inexact)
 *
 * For every good file:
 *   - png_stream rows == the reference, byte for byte;
 *   - for files of at most 8 bits per sample, also LVGL's lodepng (the decoder used for interlaced files)
 *     gives the same pixels after the same blend: both paths of image_decode.c agree;
 *   - image_decode_mem / image_decode_file with a 360x360 box == a reference box-filter downscale computed
 *     here from the reference (or the plain RGB565 picture when it already fits).
 * For every damaged file: png_stream and image_decode refuse it, without pixels. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lvgl.h"
#include "src/libs/lodepng/lodepng.h"
#include "image_decode.h"
#include "png_stream.h"

static const char *dir;

/* ---------------------------------------------------------------- helpers */

static uint8_t *load(const char *name, const char *ext, size_t *size)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s%s", dir, name, ext);
    FILE *f = fopen(p, "rb");
    if (!f) {
        fprintf(stderr, "cannot open %s\n", p);
        exit(1);
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(n ? (size_t)n : 1);
    assert(b && fread(b, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    *size = (size_t)n;
    return b;
}

static int file_read(void *ctx, void *buf, size_t len)
{
    FILE *f = ctx;
    return fread(buf, 1, len, f) == len ? 0 : ferror(f) ? PNG_IO_ERROR : PNG_IO_END;
}

typedef struct {
    uint32_t w, h;
    uint8_t *rgb;           /* w * h * 3 */
    uint32_t rows;          /* rows received; must arrive in order */
} sink_t;

static void sink_row(void *user, uint32_t y, const uint8_t *rgb)
{
    sink_t *s = user;
    assert(y == s->rows && y < s->h);
    memcpy(s->rgb + (size_t)y * s->w * 3, rgb, (size_t)s->w * 3);
    s->rows++;
}

/* Decodes a file with png_stream through a plain fread source (no skip callback: exercises read-and-drop) */
static png_status_t stream_file(const char *name, png_header_t *h, sink_t *s)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s.png", dir, name);
    FILE *f = fopen(p, "rb");
    assert(f);
    png_io_t io = {.read = file_read, .skip = NULL, .ctx = f};
    memset(s, 0, sizeof(*s));
    png_status_t e = png_stream_header(&io, h);
    if (e == PNG_OK) {
        s->w = h->width;
        s->h = h->height;
        s->rgb = malloc((size_t)s->w * s->h * 3);
        assert(s->rgb);
        e = png_stream_rows(&io, h, sink_row, s);
        if (e == PNG_OK) assert(s->rows == s->h);
    }
    fclose(f);
    return e;
}

static void expect_same(const char *what, const char *name, const uint8_t *got, const uint8_t *want, uint32_t w,
                        uint32_t h)
{
    for (size_t i = 0; i < (size_t)w * h * 3; i++) {
        if (got[i] != want[i]) {
            size_t px = i / 3;
            fprintf(stderr, "%s %s: pixel (%zu,%zu) channel %zu: got %u want %u\n", what, name, px % w, px / w,
                    i % 3, got[i], want[i]);
            exit(1);
        }
    }
}

/* LVGL's lodepng, asked for 8-bit RGBA as image_decode.c does, then blended over black the same way */
static uint8_t *lodepng_rgb(const uint8_t *data, size_t size, uint32_t w, uint32_t h)
{
    LodePNGState st;
    lodepng_state_init(&st);
    st.info_raw.colortype = LCT_RGBA;
    st.info_raw.bitdepth = 8;
    unsigned char *raw = NULL;
    unsigned dw = 0, dh = 0;
    unsigned err = lodepng_decode(&raw, &dw, &dh, &st, data, size);
    lodepng_state_cleanup(&st);
    lv_draw_buf_t *buf = (lv_draw_buf_t *)raw;
    if (err) {
        fprintf(stderr, "lodepng error %u\n", err);
        exit(1);
    }
    assert(dw == w && dh == h);
    uint8_t *out = malloc((size_t)w * h * 3);
    const uint8_t *s = buf->data;
    for (size_t i = 0; i < (size_t)w * h; i++, s += 4) {
        for (int c = 0; c < 3; c++) out[i * 3 + c] = s[3] == 255 ? s[c] : (uint8_t)((s[c] * s[3] + 127) / 255);
    }
    lv_draw_buf_destroy(buf);
    return out;
}

static uint16_t rgb565(unsigned r, unsigned g, unsigned b)
{
    return (uint16_t)((r & 0xf8) << 8 | (g & 0xfc) << 3 | b >> 3);
}

/* Independent reference for image_decode's scaler: fit the box keeping the aspect ratio, then each output
 * pixel is the rounded mean of the source pixels with x * ow / w == ox and y * oh / h == oy */
static void reference_scale(const uint8_t *rgb, uint32_t w, uint32_t h, unsigned box, uint16_t **out, unsigned *ow,
                            unsigned *oh)
{
    if (w <= box && h <= box) {
        *ow = w;
        *oh = h;
    } else if ((uint64_t)w * box >= (uint64_t)h * box) {
        *ow = box;
        *oh = (unsigned)((uint64_t)h * box / w);
    } else {
        *oh = box;
        *ow = (unsigned)((uint64_t)w * box / h);
    }
    if (!*ow) *ow = 1;
    if (!*oh) *oh = 1;
    uint64_t *sum = calloc((size_t)*ow * *oh * 4, sizeof(uint64_t));
    for (uint32_t y = 0; y < h; y++) {
        size_t oy = (size_t)((uint64_t)y * *oh / h);
        for (uint32_t x = 0; x < w; x++) {
            size_t ox = (size_t)((uint64_t)x * *ow / w);
            uint64_t *a = sum + (oy * *ow + ox) * 4;
            const uint8_t *p = rgb + ((size_t)y * w + x) * 3;
            a[0] += p[0];
            a[1] += p[1];
            a[2] += p[2];
            a[3]++;
        }
    }
    *out = malloc((size_t)*ow * *oh * 2);
    for (size_t i = 0; i < (size_t)*ow * *oh; i++) {
        uint64_t *a = sum + i * 4, n = a[3];
        (*out)[i] = rgb565((unsigned)((a[0] + n / 2) / n), (unsigned)((a[1] + n / 2) / n),
                           (unsigned)((a[2] + n / 2) / n));
    }
    free(sum);
}

/* image_decode (memory or file path) into a 360x360 box against the reference downscale */
static void check_image_decode(const char *name, const uint8_t *png, size_t size, const uint8_t *ref, uint32_t w,
                               uint32_t h, bool from_file)
{
    image_rgb565_t img;
    image_err_t e;
    if (from_file) {
        char p[512];
        snprintf(p, sizeof(p), "%s/%s.png", dir, name);
        e = image_decode_file(p, 360, 360, &img);
    } else {
        e = image_decode_mem(png, size, 360, 360, &img);
    }
    if (e != IMAGE_OK) {
        fprintf(stderr, "image_decode %s: %s\n", name, image_err_text(e));
        exit(1);
    }
    uint16_t *want;
    unsigned ow, oh;
    reference_scale(ref, w, h, 360, &want, &ow, &oh);
    assert(img.width == ow && img.height == oh && img.src_width == w && img.src_height == h);
    for (size_t i = 0; i < (size_t)ow * oh; i++) {
        if (img.pixels[i] != want[i]) {
            fprintf(stderr, "image_decode %s: pixel %zu got %04x want %04x\n", name, i, img.pixels[i], want[i]);
            exit(1);
        }
    }
    free(want);
    image_free(&img);
}

/* ---------------------------------------------------------------- cases */

static void good(const char *name, uint32_t w, uint32_t h, const uint8_t *ref)
{
    png_header_t hd;
    sink_t s;
    png_status_t e = stream_file(name, &hd, &s);
    if (e != PNG_OK) {
        fprintf(stderr, "%s: png_stream status %d\n", name, e);
        exit(1);
    }
    if (hd.width != w || hd.height != h) {
        fprintf(stderr, "%s: header says %ux%u, expected %ux%u\n", name, hd.width, hd.height, w, h);
        exit(1);
    }
    expect_same("png_stream", name, s.rgb, ref, w, h);

    size_t size;
    uint8_t *png = load(name, ".png", &size);
    if (hd.depth <= 8) {
        uint8_t *lp = lodepng_rgb(png, size, w, h);
        expect_same("lodepng vs png_stream", name, s.rgb, lp, w, h);
        free(lp);
    }
    check_image_decode(name, png, size, ref, w, h, false);
    check_image_decode(name, png, size, ref, w, h, true);
    free(png);
    free(s.rgb);
}

static void bad(const char *name)
{
    png_header_t hd;
    sink_t s;
    png_status_t e = stream_file(name, &hd, &s);
    free(s.rgb);
    if (e == PNG_OK) {
        fprintf(stderr, "%s: damaged file accepted\n", name);
        exit(1);
    }
    size_t size;
    uint8_t *png = load(name, ".png", &size);
    image_rgb565_t img;
    assert(image_decode_mem(png, size, 360, 360, &img) != IMAGE_OK && !img.pixels);
    char p[512];
    snprintf(p, sizeof(p), "%s/%s.png", dir, name);
    assert(image_decode_file(p, 360, 360, &img) != IMAGE_OK && !img.pixels);
    free(png);
}

/* ffmpeg's rgba (bytes = 4) or rgba64le (bytes = 8) decode -> R,G,B (8-bit: high bytes) blended over black */
static uint8_t *from_rgba(const uint8_t *in, uint32_t w, uint32_t h, unsigned bytes)
{
    uint8_t *out = malloc((size_t)w * h * 3);
    unsigned step = bytes / 4, hi = step - 1;   /* little-endian: the high byte is the last of each sample */
    for (size_t i = 0; i < (size_t)w * h; i++) {
        const uint8_t *p = in + i * bytes;
        unsigned a = p[3 * step + hi];
        for (unsigned c = 0; c < 3; c++) {
            unsigned v = p[c * step + hi];
            out[i * 3 + c] = a == 255 ? (uint8_t)v : (uint8_t)((v * a + 127) / 255);
        }
    }
    return out;
}

static unsigned run_list(const char *list, bool ffmpeg)
{
    char p[512], line[256];
    snprintf(p, sizeof(p), "%s/%s", dir, list);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    unsigned n = 0;
    while (fgets(line, sizeof(line), f)) {
        char name[128], kind[16];
        unsigned w, h;
        if (sscanf(line, "%127s %u %u %15s", name, &w, &h, kind) != 4) continue;
        if (!strcmp(kind, "bad")) {
            bad(name);
        } else {
            size_t size;
            unsigned bytes = !strcmp(kind, "rgba64") ? 8 : !strcmp(kind, "rgba") ? 4 : 3;
            char ext[20];
            snprintf(ext, sizeof(ext), ".%s", bytes == 3 ? "rgb" : kind);   /* "ok" and "rgb": NAME.rgb */
            uint8_t *ref = load(name, ext, &size);
            if (size != (size_t)w * h * bytes) {
                fprintf(stderr, "%s: reference is %zu bytes, not %ux%u\n", name, size, w, h);
                exit(1);
            }
            if (bytes != 3) {
                uint8_t *conv = from_rgba(ref, w, h, bytes);
                free(ref);
                ref = conv;
            }
            good(name, w, h, ref);
            free(ref);
        }
        if (ffmpeg) printf("  %s %ux%u ok\n", name, w, h);
        n++;
    }
    fclose(f);
    return n;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    dir = argv[1];
    unsigned a = run_list("cases.txt", false);
    assert(a > 0);
    printf("png_stream_test: %u hand-built files ok\n", a);
    unsigned b = run_list("ffcases.txt", true);
    printf("png_stream_test: %u ffmpeg files ok\n", b);
    puts("png_stream_test: all passed");
    return 0;
}
