/* PNG and BMP decoding to RGB565, downscaled to fit a box. See image_decode.h.
 *
 * PNG, non-interlaced (nearly all files): streamed by png_stream.c, which inflates the file piece by piece
 * and hands over one RGB row at a time; the rows go straight into the scaler below. Memory stays around
 * 100 KB of PSRAM whatever the picture size, so a 4000x3000 photo shows scaled down, and 16-bit files work.
 * From a file, the PNG is read in 4 KB pieces and never loaded whole.
 *
 * PNG, Adam7-interlaced: its rows arrive in seven passes, so it goes through the lodepng copy bundled with
 * LVGL (CONFIG_LV_USE_LODEPNG), already linked for cover art. LVGL's version is modified: lodepng_decode() hands back an lv_draw_buf_t *
 * (not a byte array) whose buffer is always 4 bytes per pixel, and it decodes the whole image at once:
 *   - the compressed IDAT chunks are first copied into one buffer (about the file size);
 *   - they are inflated into "scanlines" (native bits per pixel plus one filter byte per row);
 *   - the scanlines are unfiltered into a 4 * w * h draw buffer in the file's own pixel format;
 *   - unless the file already is 8-bit RGBA, that buffer is converted into a second 4 * w * h buffer.
 * Peak use is therefore about 8 bytes per pixel plus twice the file size, so the size is checked against the
 * free PSRAM before decoding (png_fits()). LVGL's lodepng also refuses 16-bit-per-channel files outright
 * (error 116; they would overflow the 4-byte-per-pixel buffer), so those are reported as unsupported before
 * the file is even loaded.
 *
 * Asking lodepng for 8-bit RGBA makes palette, grey, tRNS (transparent colour key) and Adam7-interlaced
 * files all arrive in one layout, R,G,B,A per pixel; alpha is then blended over black, the same way
 * png_stream.c does it, so both paths give identical pixels (tests/png_stream_test.c checks that).
 *
 * BMP is parsed here: uncompressed 1/4/8-bit palette, 16-bit (555 or bit masks), 24-bit and 32-bit
 * (bit masks), bottom-up or top-down. Rows are read one at a time, from memory or straight from the file.
 *
 * Both feed rows of RGB888 into a box-filter scaler that keeps only one output row of sums, so downscaling
 * needs no full-size intermediate image. */
#include <inttypes.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "lvgl.h"
#include "src/libs/lodepng/lodepng.h"
#include "image_decode.h"
#include "png_stream.h"

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#define BIG_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define BIG_FREE(p)  heap_caps_free(p)
#define NOW_US()     esp_timer_get_time()
#else   /* host test build */
#define BIG_ALLOC(n) malloc(n)
#define BIG_FREE(p)  free(p)
#define NOW_US()     0
#endif

#define YIELD_US       100000               /* streamed PNG: let other tasks run this often (see png_row) */

#define MAX_DIM        16384                /* longest side accepted, any format */
#define MAX_PNG_PIXELS (8u * 1024 * 1024)   /* lodepng (interlaced PNG) hard cap; the free-PSRAM check is lower */
#define PSRAM_RESERVE  (1024 * 1024)        /* left free for the rest of the firmware while decoding */

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | p[1] << 8 | p[0]; }
static unsigned le16(const uint8_t *p) { return p[1] << 8 | p[0]; }

static const uint8_t png_sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};

static bool is_png(const uint8_t *p, size_t n) { return n >= 8 && !memcmp(p, png_sig, 8); }
static bool is_bmp(const uint8_t *p, size_t n) { return n >= 2 && p[0] == 'B' && p[1] == 'M'; }

static uint16_t rgb565(unsigned r, unsigned g, unsigned b)
{
    return (uint16_t)((r & 0xf8) << 8 | (g & 0xfc) << 3 | b >> 3);
}

/* True if a decode needing `peak` bytes in all, with `block` bytes as its largest single buffer, fits in the
 * free PSRAM. The host build has no such limit. */
static bool psram_fits(uint64_t peak, uint64_t block)
{
#ifdef ESP_PLATFORM
    return heap_caps_get_free_size(MALLOC_CAP_SPIRAM) >= peak + PSRAM_RESERVE &&
           heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) >= block;
#else
    (void)peak;
    (void)block;
    return true;
#endif
}

/* ---------------------------------------------------------------- box-filter scaler */

/* Output size: the source size if it fits the box, else the largest size with the same aspect that does */
static void fit(uint32_t w, uint32_t h, unsigned max_w, unsigned max_h, unsigned *ow, unsigned *oh)
{
    if (w <= max_w && h <= max_h) {
        *ow = w;
        *oh = h;
    } else if ((uint64_t)w * max_h >= (uint64_t)h * max_w) {      /* wider than the box: width limits */
        *ow = max_w;
        *oh = (unsigned)((uint64_t)h * max_w / w);
    } else {
        *oh = max_h;
        *ow = (unsigned)((uint64_t)w * max_h / h);
    }
    if (!*ow) *ow = 1;
    if (!*oh) *oh = 1;
}

/* Each output pixel is the average of the source pixels that map onto it (source x -> x * ow / w). Rows may
 * arrive top-down or bottom-up (BMP): the mapping is monotonic either way, so the rows of one output row
 * always arrive together and only that output row's sums are kept. */
typedef struct {
    uint32_t w, h;
    unsigned ow, oh;
    uint16_t *out;          /* ow * oh result, PSRAM */
    uint32_t *acc;          /* R,G,B sums of the output row being built, ow * 3 */
    uint16_t *col_of;       /* output column of each source column, w entries */
    uint32_t *col_n;        /* number of source columns per output column, ow entries */
    long oy;                /* output row held in acc, -1 when none */
    uint32_t rows;          /* source rows summed into acc */
} scaler_t;

static void scaler_free(scaler_t *s)
{
    BIG_FREE(s->acc);
    BIG_FREE(s->col_of);
    BIG_FREE(s->col_n);
    BIG_FREE(s->out);
    memset(s, 0, sizeof(*s));
}

static bool scaler_init(scaler_t *s, uint32_t w, uint32_t h, unsigned max_w, unsigned max_h)
{
    memset(s, 0, sizeof(*s));
    s->w = w;
    s->h = h;
    s->oy = -1;
    fit(w, h, max_w, max_h, &s->ow, &s->oh);
    /* All in PSRAM: col_of alone is 8 KB for a 4000-pixel-wide picture, and internal RAM is scarce */
    s->out = BIG_ALLOC((size_t)s->ow * s->oh * 2);
    s->acc = BIG_ALLOC((size_t)s->ow * 3 * sizeof(uint32_t));
    s->col_of = BIG_ALLOC((size_t)w * sizeof(uint16_t));
    s->col_n = BIG_ALLOC((size_t)s->ow * sizeof(uint32_t));
    if (!s->out || !s->acc || !s->col_of || !s->col_n) {
        scaler_free(s);
        return false;
    }
    memset(s->acc, 0, (size_t)s->ow * 3 * sizeof(uint32_t));
    memset(s->col_n, 0, (size_t)s->ow * sizeof(uint32_t));
    for (uint32_t x = 0; x < w; x++) {
        s->col_of[x] = (uint16_t)((uint64_t)x * s->ow / w);
        s->col_n[s->col_of[x]]++;
    }
    return true;
}

/* Writes the finished output row from the sums (rounded averages) and clears them */
static void scaler_flush(scaler_t *s)
{
    if (!s->rows) return;
    uint16_t *dst = s->out + (size_t)s->oy * s->ow;
    for (unsigned ox = 0; ox < s->ow; ox++) {
        uint32_t n = s->col_n[ox] * s->rows, *a = s->acc + ox * 3;
        dst[ox] = rgb565((a[0] + n / 2) / n, (a[1] + n / 2) / n, (a[2] + n / 2) / n);
    }
    memset(s->acc, 0, (size_t)s->ow * 3 * sizeof(uint32_t));
    s->rows = 0;
}

/* Adds source row y (w pixels of R,G,B) */
static void scaler_row(scaler_t *s, uint32_t y, const uint8_t *rgb)
{
    long oy = (long)((uint64_t)y * s->oh / s->h);
    if (oy != s->oy) {
        scaler_flush(s);
        s->oy = oy;
    }
    for (uint32_t x = 0; x < s->w; x++, rgb += 3) {
        uint32_t *a = s->acc + s->col_of[x] * 3;
        a[0] += rgb[0];
        a[1] += rgb[1];
        a[2] += rgb[2];
    }
    s->rows++;
}

/* Hands the result to out and frees the rest */
static void scaler_finish(scaler_t *s, image_rgb565_t *out)
{
    scaler_flush(s);
    out->width = s->ow;
    out->height = s->oh;
    out->pixels = s->out;
    s->out = NULL;
    scaler_free(s);
}

/* ---------------------------------------------------------------- PNG, streamed (png_stream.c) */

static image_err_t png_err(png_status_t e)
{
    switch (e) {
        case PNG_OK: return IMAGE_OK;
        case PNG_ERR_FORMAT: return IMAGE_ERR_FORMAT;
        case PNG_ERR_CORRUPT: return IMAGE_ERR_CORRUPT;
        case PNG_ERR_INTERLACED: return IMAGE_ERR_UNSUPPORTED;
        case PNG_ERR_NO_MEMORY: return IMAGE_ERR_NO_MEMORY;
        case PNG_ERR_IO: return IMAGE_ERR_IO;
    }
    return IMAGE_ERR_CORRUPT;
}

typedef struct {
    scaler_t s;
    int64_t yielded_at;     /* NOW_US() of the last yield */
} png_job_t;

/* Row callback: into the scaler. A 12-Mpixel PNG takes seconds, and the photo viewer decodes on the LVGL
 * task: every YIELD_US it sleeps one tick, so lower-priority tasks and the idle task (watched by the task
 * watchdog) still run meanwhile. */
static void png_row(void *user, uint32_t y, const uint8_t *rgb)
{
    png_job_t *job = user;
    scaler_row(&job->s, y, rgb);
#ifdef ESP_PLATFORM
    if (NOW_US() - job->yielded_at > YIELD_US) {
        vTaskDelay(1);
        job->yielded_at = NOW_US();
    }
#endif
}

/* Decodes a non-interlaced PNG whose header png_stream_header() has just read from io */
static image_err_t decode_png_stream(const png_io_t *io, const png_header_t *h, unsigned max_w, unsigned max_h,
                                     image_rgb565_t *out)
{
    if (h->width > MAX_DIM || h->height > MAX_DIM) return IMAGE_ERR_TOO_BIG;
    png_job_t job = {.yielded_at = NOW_US()};
    if (!scaler_init(&job.s, h->width, h->height, max_w, max_h)) return IMAGE_ERR_NO_MEMORY;
    int64_t t0 = NOW_US();
    png_status_t e = png_stream_rows(io, h, png_row, &job);
    if (e != PNG_OK) {
        scaler_free(&job.s);
        return png_err(e);
    }
    scaler_finish(&job.s, out);
#ifdef ESP_PLATFORM
    ESP_LOGI("image", "PNG %" PRIu32 "x%" PRIu32 " (%u-bit, type %u) streamed in %d ms", h->width, h->height,
             h->depth, h->color_type, (int)((NOW_US() - t0) / 1000));
#else
    (void)t0;
#endif
    return IMAGE_OK;
}

/* Byte sources for png_stream: a memory block, or a file read front to back */
typedef struct {
    const uint8_t *p;
    size_t size, pos;
} mem_src_t;

static int mem_read(void *ctx, void *buf, size_t len)
{
    mem_src_t *m = ctx;
    if (len > m->size - m->pos) return PNG_IO_END;
    memcpy(buf, m->p + m->pos, len);
    m->pos += len;
    return 0;
}

static int mem_skip(void *ctx, size_t len)
{
    mem_src_t *m = ctx;
    if (len > m->size - m->pos) return PNG_IO_END;
    m->pos += len;
    return 0;
}

static int file_read(void *ctx, void *buf, size_t len)
{
    FILE *f = ctx;
    if (fread(buf, 1, len, f) == len) return 0;
    return ferror(f) ? PNG_IO_ERROR : PNG_IO_END;
}

/* Seeking past the end succeeds; the next read then reports the truncation */
static int file_skip(void *ctx, size_t len)
{
    FILE *f = ctx;
    while (len) {
        long k = len > 0x40000000 ? 0x40000000 : (long)len;   /* long may be 32-bit */
        if (fseek(f, k, SEEK_CUR)) return PNG_IO_ERROR;
        len -= (size_t)k;
    }
    return 0;
}

/* ---------------------------------------------------------------- PNG, interlaced (lodepng) */

/* Checks a PNG's size against the hard caps and the free PSRAM (see the memory notes at the top).
 * extra: bytes needed besides lodepng's buffers (the IDAT copy, plus the file itself if not loaded yet). */
static image_err_t png_fits(uint32_t w, uint32_t h, unsigned depth, unsigned ctype, uint64_t extra,
                            unsigned max_w, unsigned max_h)
{
    unsigned channels;
    switch (ctype) {
        case 0: channels = 1; break;    /* grey */
        case 2: channels = 3; break;    /* RGB */
        case 3: channels = 1; break;    /* palette */
        case 4: channels = 2; break;    /* grey + alpha */
        case 6: channels = 4; break;    /* RGBA */
        default: return IMAGE_ERR_CORRUPT;
    }
    unsigned bpp = channels * depth;
    if (!w || !h || !depth) return IMAGE_ERR_CORRUPT;
    if (depth > 8) return IMAGE_ERR_UNSUPPORTED;    /* LVGL's lodepng has no 16-bit support, see the top */
    if (w > MAX_DIM || h > MAX_DIM || (uint64_t)w * h > MAX_PNG_PIXELS) return IMAGE_ERR_TOO_BIG;

    uint64_t buf = (uint64_t)w * h * 4;
    /* Inflated rows: one filter byte each, plus up to 7 extra partial rows per row for Adam7 passes */
    uint64_t scan = (uint64_t)h * (8 + ((uint64_t)w * bpp + 7) / 8);
    bool rgba8 = ctype == 6 && depth == 8;          /* already the requested format: no conversion buffer */
    uint64_t lode = rgba8 || scan > buf ? scan + buf : 2 * buf;
    uint64_t peak = extra + lode + (uint64_t)max_w * max_h * 2 + (uint64_t)w * 2;
    return psram_fits(peak, buf) ? IMAGE_OK : IMAGE_ERR_TOO_BIG;
}

static image_err_t decode_png(const uint8_t *data, size_t size, unsigned max_w, unsigned max_h,
                              image_rgb565_t *out)
{
    LodePNGState st;
    lodepng_state_init(&st);
    unsigned w = 0, h = 0;
    unsigned ierr = lodepng_inspect(&w, &h, &st, data, size);
    out->src_width = w;
    out->src_height = h;
    image_err_t err = ierr == 116 ? IMAGE_ERR_UNSUPPORTED : ierr ? IMAGE_ERR_CORRUPT :  /* 116: 16-bit */
                      png_fits(w, h, st.info_png.color.bitdepth, st.info_png.color.colortype, size, max_w, max_h);
    if (err != IMAGE_OK) {
        lodepng_state_cleanup(&st);
        return err;
    }

    st.info_raw.colortype = LCT_RGBA;
    st.info_raw.bitdepth = 8;
    st.decoder.read_text_chunks = 0;
    st.decoder.remember_unknown_chunks = 0;
    st.decoder.max_icc_size = 256 * 1024;
    /* Bounds inflate output (zip-bomb guard): pixels at <= 4 bytes (depth <= 8) plus the filter bytes of all
     * Adam7 passes */
    st.decoder.zlibsettings.max_output_size = (size_t)w * h * 4 + (size_t)h * 14;
    unsigned char *raw = NULL;
    unsigned lerr = lodepng_decode(&raw, &w, &h, &st, data, size);
    lodepng_state_cleanup(&st);
    lv_draw_buf_t *decoded = (lv_draw_buf_t *)raw;   /* LVGL's lodepng returns a draw buffer, see the top */
    if (lerr) {
        if (decoded) lv_draw_buf_destroy(decoded);
        /* lodepng error codes: 83 "alloc fail", 116 "bitdepths > 8 bits per channel are not supported" */
        return lerr == 83 ? IMAGE_ERR_NO_MEMORY : lerr == 116 ? IMAGE_ERR_UNSUPPORTED : IMAGE_ERR_CORRUPT;
    }

    scaler_t s;
    uint8_t *rgb = malloc((size_t)w * 3);
    if (!rgb || !scaler_init(&s, w, h, max_w, max_h)) {
        free(rgb);
        lv_draw_buf_destroy(decoded);
        return IMAGE_ERR_NO_MEMORY;
    }
    /* lodepng packs rows tightly (w * 4 bytes), which is also the stride it gave the draw buffer */
    const uint8_t *src = decoded->data;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *d = rgb;
        for (uint32_t x = 0; x < w; x++, src += 4, d += 3) {
            unsigned a = src[3];
            if (a == 255) {
                d[0] = src[0];
                d[1] = src[1];
                d[2] = src[2];
            } else {        /* over black: colour * alpha, rounded */
                d[0] = (uint8_t)((src[0] * a + 127) / 255);
                d[1] = (uint8_t)((src[1] * a + 127) / 255);
                d[2] = (uint8_t)((src[2] * a + 127) / 255);
            }
        }
        scaler_row(&s, y, rgb);
    }
    free(rgb);
    lv_draw_buf_destroy(decoded);
    scaler_finish(&s, out);
    return IMAGE_OK;
}

/* Interlaced PNG file: lodepng needs it whole in memory. head: the first n bytes of the file. */
static image_err_t decode_png_whole_file(FILE *f, const uint8_t *head, size_t n, unsigned max_w, unsigned max_h,
                                         image_rgb565_t *out)
{
    image_err_t err;
    long size = -1;
    if (n >= 26 && fseek(f, 0, SEEK_END) == 0) size = ftell(f);
    if (size <= 0 || memcmp(head + 12, "IHDR", 4)) {
        err = IMAGE_ERR_CORRUPT;
    } else {
        /* Refuse before loading: the file buffer and lodepng's IDAT copy both count */
        err = png_fits(out->src_width, out->src_height, head[24], head[25], 2 * (uint64_t)size, max_w, max_h);
    }
    uint8_t *buf = err == IMAGE_OK ? BIG_ALLOC((size_t)size) : NULL;
    if (err == IMAGE_OK && !buf) err = IMAGE_ERR_NO_MEMORY;
    if (buf) {
        if (fseek(f, 0, SEEK_SET) == 0 && fread(buf, 1, (size_t)size, f) == (size_t)size)
            err = decode_png(buf, (size_t)size, max_w, max_h, out);
        else
            err = IMAGE_ERR_IO;
        BIG_FREE(buf);
    }
    return err;
}

/* ---------------------------------------------------------------- BMP */
/* Byte source for the BMP reader: a memory block or an open file */
typedef struct {
    const uint8_t *mem;
    size_t size;
    FILE *f;
} src_t;

static bool src_read(const src_t *s, uint64_t off, void *buf, size_t n)
{
    if (s->mem) {
        if (off > s->size || n > s->size - off) return false;
        memcpy(buf, s->mem + off, n);
        return true;
    }
    return off <= 0x7fffffff && fseek(s->f, (long)off, SEEK_SET) == 0 && fread(buf, 1, n, s->f) == n;
}

/* One colour channel of a bit-field pixel, scaled to 0..255 (a 0 mask gives 0) */
typedef struct { uint32_t mask; unsigned shift, bits; } channel_t;

static channel_t channel(uint32_t mask)
{
    channel_t c = {mask, 0, 0};
    if (!mask) return c;
    while (!(mask & 1)) { mask >>= 1; c.shift++; }
    while (mask & 1) { mask >>= 1; c.bits++; }
    return c;
}

static uint8_t channel_get(const channel_t *c, uint32_t px)
{
    if (!c->bits) return 0;
    uint32_t v = (px & c->mask) >> c->shift;
    return c->bits >= 8 ? (uint8_t)(v >> (c->bits - 8)) : (uint8_t)(v * 255 / ((1u << c->bits) - 1));
}

static image_err_t decode_bmp(const src_t *src, unsigned max_w, unsigned max_h, image_rgb565_t *out)
{
    /* File header (14) + info header (40) + the three bit masks that follow a 40-byte header (12). Larger
     * V4/V5 headers hold the masks at the same offset, and the old 12-byte OS/2 header has none. */
    uint8_t hd[66] = {0};
    if (!src_read(src, 0, hd, 18)) return IMAGE_ERR_CORRUPT;
    uint32_t dib = le32(hd + 14), off_bits = le32(hd + 10);
    int32_t w, h;
    unsigned bpp, comp = 0, pal_entry, ncolors = 0;
    if (dib == 12) {                                    /* BITMAPCOREHEADER */
        if (!src_read(src, 0, hd, 26)) return IMAGE_ERR_CORRUPT;
        w = (int32_t)le16(hd + 18);
        h = (int16_t)le16(hd + 20);
        bpp = le16(hd + 24);
        pal_entry = 3;
    } else if (dib >= 40) {                             /* BITMAPINFOHEADER and later */
        if (!src_read(src, 0, hd, 54)) return IMAGE_ERR_CORRUPT;
        w = (int32_t)le32(hd + 18);
        h = (int32_t)le32(hd + 22);
        bpp = le16(hd + 28);
        comp = le32(hd + 30);
        ncolors = le32(hd + 46);
        pal_entry = 4;
        if ((comp == 3 || comp == 6) && !src_read(src, 54, hd + 54, 12)) return IMAGE_ERR_CORRUPT;
    } else {
        return IMAGE_ERR_CORRUPT;
    }
    bool top_down = h < 0;                              /* negative height: rows stored top row first */
    uint32_t aw = (uint32_t)w, ah = top_down ? (uint32_t)-(int64_t)h : (uint32_t)h;
    if (w <= 0 || !ah) return IMAGE_ERR_CORRUPT;
    out->src_width = aw;
    out->src_height = ah;
    if (aw > MAX_DIM || ah > MAX_DIM) return IMAGE_ERR_TOO_BIG;

    /* 3 = BI_BITFIELDS, 6 = BI_ALPHABITFIELDS (alpha ignored); 1/2 (RLE) and 4/5 (JPEG/PNG inside) are not
     * handled */
    bool masks = comp == 3 || comp == 6;
    bool ok = (comp == 0 && (bpp == 1 || bpp == 4 || bpp == 8 || bpp == 16 || bpp == 24 || bpp == 32)) ||
              (masks && (bpp == 16 || bpp == 32));
    if (!ok) return IMAGE_ERR_UNSUPPORTED;

    channel_t ch[3];
    if (masks) {
        for (int i = 0; i < 3; i++) ch[i] = channel(le32(hd + 54 + i * 4));
    } else if (bpp == 16) {                             /* default 16-bit layout is X1R5G5B5 */
        ch[0] = channel(0x7c00); ch[1] = channel(0x03e0); ch[2] = channel(0x001f);
    } else {
        ch[0] = channel(0xff0000); ch[1] = channel(0xff00); ch[2] = channel(0xff);
    }

    uint8_t pal[256][3] = {{0}};                        /* R,G,B; indexes past the stored palette stay black */
    if (bpp <= 8) {
        unsigned n = ncolors && ncolors < (1u << bpp) ? ncolors : 1u << bpp;
        uint8_t raw[256 * 4];
        if (!src_read(src, 14 + (uint64_t)dib, raw, (size_t)n * pal_entry)) return IMAGE_ERR_CORRUPT;
        for (unsigned i = 0; i < n; i++) {              /* stored as B,G,R(,0) */
            pal[i][0] = raw[i * pal_entry + 2];
            pal[i][1] = raw[i * pal_entry + 1];
            pal[i][2] = raw[i * pal_entry];
        }
    }

    size_t stride = (size_t)(((uint64_t)aw * bpp + 31) / 32 * 4);   /* rows are padded to 4 bytes */
    uint8_t *row = malloc(stride), *rgb = malloc((size_t)aw * 3);
    scaler_t s;
    if (!row || !rgb || !scaler_init(&s, aw, ah, max_w, max_h)) {
        free(row);
        free(rgb);
        return IMAGE_ERR_NO_MEMORY;
    }
    image_err_t err = IMAGE_OK;
    for (uint32_t i = 0; i < ah && err == IMAGE_OK; i++) {
        if (!src_read(src, off_bits + (uint64_t)i * stride, row, stride)) {
            err = IMAGE_ERR_CORRUPT;
            break;
        }
        uint8_t *d = rgb;
        for (uint32_t x = 0; x < aw; x++, d += 3) {
            if (bpp <= 8) {
                unsigned bit = x * bpp, idx = (row[bit / 8] >> (8 - bpp - bit % 8)) & ((1u << bpp) - 1);
                memcpy(d, pal[idx], 3);
            } else if (bpp == 24) {
                d[0] = row[x * 3 + 2];
                d[1] = row[x * 3 + 1];
                d[2] = row[x * 3];
            } else {
                uint32_t px = bpp == 16 ? le16(row + x * 2) : le32(row + x * 4);
                for (int c = 0; c < 3; c++) d[c] = channel_get(&ch[c], px);
            }
        }
        scaler_row(&s, top_down ? i : ah - 1 - i, rgb);
    }
    free(row);
    free(rgb);
    if (err == IMAGE_OK) scaler_finish(&s, out);
    else scaler_free(&s);
    return err;
}

/* ---------------------------------------------------------------- public */

image_err_t image_decode_mem(const uint8_t *data, size_t size, unsigned max_w, unsigned max_h,
                             image_rgb565_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!data || !max_w || !max_h) return IMAGE_ERR_FORMAT;
    if (is_png(data, size)) {
        mem_src_t m = {.p = data, .size = size};
        png_io_t io = {.read = mem_read, .skip = mem_skip, .ctx = &m};
        png_header_t h;
        png_status_t e = png_stream_header(&io, &h);
        if (e != PNG_OK) return png_err(e);
        out->src_width = h.width;
        out->src_height = h.height;
        if (h.interlace) return decode_png(data, size, max_w, max_h, out);
        return decode_png_stream(&io, &h, max_w, max_h, out);
    }
    if (is_bmp(data, size)) {
        src_t src = {.mem = data, .size = size};
        return decode_bmp(&src, max_w, max_h, out);
    }
    return IMAGE_ERR_FORMAT;
}

image_err_t image_decode_file(const char *path, unsigned max_w, unsigned max_h, image_rgb565_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!max_w || !max_h) return IMAGE_ERR_FORMAT;
    FILE *f = fopen(path, "rb");
    if (!f) return IMAGE_ERR_IO;

    /* PNG signature (8) + IHDR chunk length/type (8) + width, height, depth, colour type (10) */
    uint8_t head[26];
    size_t n = fread(head, 1, sizeof(head), f);
    image_err_t err;
    if (is_png(head, n)) {
        /* Streamed from the file (never loaded whole) unless interlaced */
        png_header_t h;
        png_io_t io = {.read = file_read, .skip = file_skip, .ctx = f};
        png_status_t e = fseek(f, 0, SEEK_SET) ? PNG_ERR_IO : png_stream_header(&io, &h);
        if (e == PNG_OK) {
            out->src_width = h.width;
            out->src_height = h.height;
        }
        if (e != PNG_OK) err = png_err(e);
        else if (!h.interlace) err = decode_png_stream(&io, &h, max_w, max_h, out);
        else err = decode_png_whole_file(f, head, n, max_w, max_h, out);
    } else if (is_bmp(head, n)) {
        src_t src = {.f = f};
        err = decode_bmp(&src, max_w, max_h, out);
    } else {
        err = IMAGE_ERR_FORMAT;
    }
    fclose(f);
    return err;
}

void image_free(image_rgb565_t *img)
{
    if (!img) return;
    BIG_FREE(img->pixels);
    memset(img, 0, sizeof(*img));
}

const char *image_err_text(image_err_t err)
{
    switch (err) {
        case IMAGE_OK: return "OK";
        case IMAGE_ERR_FORMAT: return "Unknown image format";
        case IMAGE_ERR_CORRUPT: return "Damaged image";
        case IMAGE_ERR_UNSUPPORTED: return "Unsupported image type";
        case IMAGE_ERR_TOO_BIG: return "Image too large";
        case IMAGE_ERR_NO_MEMORY: return "Not enough memory";
        case IMAGE_ERR_IO: return "Cannot read file";
    }
    return "Error";
}
