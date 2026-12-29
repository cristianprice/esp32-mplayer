/* Streaming PNG decoder. See png_stream.h.
 *
 * File layout (PNG spec, ISO/IEC 15948, sections 5 and 11): signature, then chunks of
 *   length(4, big-endian) type(4) data(length) CRC-32(4, over type + data)
 * IHDR first, PLTE before the first IDAT, the IDAT chunks back to back, IEND last.
 *
 * The concatenated IDAT data is one zlib stream (RFC 1950/1951). It is inflated with miniz's tinfl
 * (third_party/miniz) into a 32 KB circular window, the minimum tinfl needs for a wrapping output buffer;
 * each piece of output is cut into "scanlines" of one filter-type byte + stride bytes (section 7.2). A
 * scanline is unfiltered against the previous one (section 9: None, Sub, Up, Average, Paeth), converted to
 * 8-bit RGBA, blended over black and handed to the caller. Only two scanlines are kept at any time.
 *
 * Colour conversion follows lodepng (which image_decode.c uses for interlaced files), so both paths give the
 * same pixels: 16-bit samples keep their high byte; 1/2/4-bit grey is scaled by 255 / (2^depth - 1);
 * tRNS colour keys are compared with the full-precision sample; a palette index past the palette is opaque
 * black; alpha blends over black as (c * a + 127) / 255.
 *
 * Every length and value from the file is untrusted: chunk lengths are capped by the spec's 2^31 - 1, rows are
 * counted so the zlib stream cannot produce more (or fewer) bytes than the picture needs, and all buffers are
 * sized from the validated header. */
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "png_stream.h"
#include "third_party/miniz/miniz.h"

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
/* Internal RAM is the scarce resource: all decoder memory goes to PSRAM */
#define PNG_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define PNG_FREE(p)  heap_caps_free(p)
#else   /* host test build */
#define PNG_ALLOC(n) malloc(n)
#define PNG_FREE(p)  free(p)
#endif

#define IN_BUF        4096                 /* compressed bytes read from the source at a time */
#define MAX_CHUNK     0x7fffffffu          /* PNG spec 5.3: chunk lengths are below 2^31 */
#define MAX_ROW_BYTES (64u * 1024 * 1024)  /* sanity cap on one scanline (2^31 pixels would pass the spec) */

static const uint8_t signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};

/* Decoder state for one png_stream_rows() call; in PSRAM (about 48 KB, mostly the inflater) */
typedef struct {
    tinfl_decompressor inf;             /* inflater state (Huffman tables) */
    uint8_t window[TINFL_LZ_DICT_SIZE]; /* inflater output: also its LZ77 history, so it must be 32 KB */
    size_t win_pos;                     /* where the next output goes in window */
    uint8_t in[IN_BUF];                 /* compressed data, and scratch for small chunks */
    uint32_t crc_table[256];

    uint8_t pal[256][4];                /* palette as R,G,B,A (A from tRNS, else 255) */
    unsigned pal_n;
    bool have_key;                      /* tRNS colour key (grey: key[0]; RGB: key[0..2]), full precision */
    uint16_t key[3];

    const png_header_t *h;
    size_t stride;                      /* bytes of one row of samples, without the filter byte */
    unsigned bpp;                       /* bytes per pixel for filtering (at least 1, PNG spec 9.2) */
    uint8_t *cur, *prev;                /* scanline being collected / the previous one, unfiltered; each is
                                         * 1 filter byte + stride bytes (prev starts as zeros) */
    size_t fill;                        /* bytes of cur collected so far */
    uint32_t y;                         /* rows delivered */
    uint8_t *rgb;                       /* width * 3: the row handed to the caller */
    bool z_done;                        /* the zlib stream ended (Adler-32 checked) */
    png_row_cb_t row;
    void *user;
} state_t;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | p[2] << 8 | p[3]; }

/* CRC-32 as in zlib (PNG spec annex D): reflected polynomial 0xEDB88320. Without a table it goes bit by bit
 * (only used for the 17-byte IHDR). */
static uint32_t crc_update(const uint32_t *table, uint32_t crc, const uint8_t *p, size_t n)
{
    crc = ~crc;
    while (n--) {
        if (table) {
            crc = table[(crc ^ *p++) & 0xff] ^ (crc >> 8);
        } else {
            crc ^= *p++;
            for (int k = 0; k < 8; k++) crc = crc & 1 ? 0xEDB88320u ^ (crc >> 1) : crc >> 1;
        }
    }
    return ~crc;
}

static void crc_make_table(uint32_t *table)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[i] = c;
    }
}

/* Reads exactly n bytes; a short source is a truncated (corrupt) file */
static png_status_t rd(const png_io_t *io, void *buf, size_t n)
{
    int r = io->read(io->ctx, buf, n);
    return r == 0 ? PNG_OK : r == PNG_IO_END ? PNG_ERR_CORRUPT : PNG_ERR_IO;
}

static unsigned channels_of(uint8_t color_type)
{
    switch (color_type) {
        case 0: return 1;   /* grey */
        case 2: return 3;   /* RGB */
        case 3: return 1;   /* palette index */
        case 4: return 2;   /* grey + alpha */
        case 6: return 4;   /* RGBA */
    }
    return 0;
}

png_status_t png_stream_header(const png_io_t *io, png_header_t *h)
{
    /* signature(8) + IHDR length(4) type(4) data(13) CRC(4) */
    uint8_t b[33];
    memset(h, 0, sizeof(*h));
    int r = io->read(io->ctx, b, 8);
    if (r == PNG_IO_ERROR) return PNG_ERR_IO;
    if (r != 0 || memcmp(b, signature, 8)) return PNG_ERR_FORMAT;
    png_status_t st = rd(io, b + 8, 25);
    if (st != PNG_OK) return st;
    if (be32(b + 8) != 13 || memcmp(b + 12, "IHDR", 4)) return PNG_ERR_CORRUPT;
    h->width = be32(b + 16);
    h->height = be32(b + 20);
    h->depth = b[24];
    h->color_type = b[25];
    h->interlace = b[28];
    if (crc_update(NULL, 0, b + 12, 17) != be32(b + 29)) return PNG_ERR_CORRUPT;
    /* PNG spec 11.2.2: sizes 1 .. 2^31-1, compression and filter method 0, interlace 0 or 1, and only these
     * colour type / bit depth pairs */
    if (!h->width || !h->height || h->width > MAX_CHUNK || h->height > MAX_CHUNK) return PNG_ERR_CORRUPT;
    if (b[26] != 0 || b[27] != 0 || h->interlace > 1) return PNG_ERR_CORRUPT;
    bool ok;
    switch (h->color_type) {
        case 0: ok = h->depth == 1 || h->depth == 2 || h->depth == 4 || h->depth == 8 || h->depth == 16; break;
        case 3: ok = h->depth == 1 || h->depth == 2 || h->depth == 4 || h->depth == 8; break;
        case 2: case 4: case 6: ok = h->depth == 8 || h->depth == 16; break;
        default: ok = false;
    }
    return ok ? PNG_OK : PNG_ERR_CORRUPT;
}

/* ---------------------------------------------------------------- rows */

static uint8_t paeth(int a, int b, int c)
{
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return (uint8_t)(pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
}

/* Undoes the row filter (PNG spec 9.2) in place: r = this row, u = the row above (unfiltered), n bytes */
static bool unfilter(uint8_t type, uint8_t *r, const uint8_t *u, size_t n, unsigned bpp)
{
    size_t i;
    switch (type) {
        case 0:
            break;
        case 1:     /* Sub */
            for (i = bpp; i < n; i++) r[i] += r[i - bpp];
            break;
        case 2:     /* Up */
            for (i = 0; i < n; i++) r[i] += u[i];
            break;
        case 3:     /* Average */
            for (i = 0; i < bpp && i < n; i++) r[i] += u[i] >> 1;
            for (; i < n; i++) r[i] += (uint8_t)((r[i - bpp] + u[i]) >> 1);
            break;
        case 4:     /* Paeth: with no left neighbour it reduces to Up */
            for (i = 0; i < bpp && i < n; i++) r[i] += u[i];
            for (; i < n; i++) r[i] += paeth(r[i - bpp], u[i], u[i - bpp]);
            break;
        default:
            return false;
    }
    return true;
}

/* Sample x of a row packed at 1, 2 or 4 bits, leftmost pixel in the high bits (PNG spec 7.2) */
static unsigned packed(const uint8_t *r, uint32_t x, unsigned depth)
{
    size_t bit = (size_t)x * depth;
    return (r[bit / 8] >> (8 - depth - bit % 8)) & ((1u << depth) - 1);
}

static uint8_t over_black(unsigned c, unsigned a)
{
    return (uint8_t)((c * a + 127) / 255);
}

/* Converts one unfiltered row (the file's format) to blended RGB in s->rgb */
static void convert(state_t *s, const uint8_t *r)
{
    const png_header_t *h = s->h;
    const unsigned d = h->depth;
    uint8_t *o = s->rgb;
    for (uint32_t x = 0; x < h->width; x++, o += 3) {
        unsigned R, G, B, A = 255;
        switch (h->color_type) {
            case 0: {
                unsigned raw, v;
                if (d == 16) {
                    raw = r[2 * x] << 8 | r[2 * x + 1];
                    v = r[2 * x];
                } else if (d == 8) {
                    raw = v = r[x];
                } else {
                    raw = packed(r, x, d);
                    v = raw * 255 / ((1u << d) - 1);
                }
                R = G = B = v;
                if (s->have_key && raw == s->key[0]) A = 0;
                break;
            }
            case 2:
                if (d == 16) {
                    const uint8_t *p = r + 6 * (size_t)x;
                    R = p[0];
                    G = p[2];
                    B = p[4];
                    if (s->have_key && (unsigned)(p[0] << 8 | p[1]) == s->key[0] &&
                        (unsigned)(p[2] << 8 | p[3]) == s->key[1] && (unsigned)(p[4] << 8 | p[5]) == s->key[2])
                        A = 0;
                } else {
                    const uint8_t *p = r + 3 * (size_t)x;
                    R = p[0];
                    G = p[1];
                    B = p[2];
                    if (s->have_key && R == s->key[0] && G == s->key[1] && B == s->key[2]) A = 0;
                }
                break;
            case 3: {
                unsigned i = d == 8 ? r[x] : packed(r, x, d);
                if (i < s->pal_n) {
                    R = s->pal[i][0];
                    G = s->pal[i][1];
                    B = s->pal[i][2];
                    A = s->pal[i][3];
                } else {
                    R = G = B = 0;      /* index past the palette: black, as lodepng does */
                }
                break;
            }
            case 4:
                if (d == 16) {
                    R = G = B = r[4 * (size_t)x];
                    A = r[4 * (size_t)x + 2];
                } else {
                    R = G = B = r[2 * (size_t)x];
                    A = r[2 * (size_t)x + 1];
                }
                break;
            default: {  /* 6: RGBA */
                const uint8_t *p = r + (d == 16 ? 8 : 4) * (size_t)x;
                unsigned step = d == 16 ? 2 : 1;
                R = p[0];
                G = p[step];
                B = p[2 * step];
                A = p[3 * step];
                break;
            }
        }
        if (A == 255) {
            o[0] = (uint8_t)R;
            o[1] = (uint8_t)G;
            o[2] = (uint8_t)B;
        } else {
            o[0] = over_black(R, A);
            o[1] = over_black(G, A);
            o[2] = over_black(B, A);
        }
    }
}

/* Takes n inflated bytes: fills scanlines and delivers each finished row */
static png_status_t take(state_t *s, const uint8_t *p, size_t n)
{
    while (n) {
        if (s->y >= s->h->height) return PNG_ERR_CORRUPT;   /* more data than the picture holds */
        size_t k = s->stride + 1 - s->fill;
        if (k > n) k = n;
        memcpy(s->cur + s->fill, p, k);
        s->fill += k;
        p += k;
        n -= k;
        if (s->fill == s->stride + 1) {
            if (!unfilter(s->cur[0], s->cur + 1, s->prev + 1, s->stride, s->bpp)) return PNG_ERR_CORRUPT;
            convert(s, s->cur + 1);
            s->row(s->user, s->y++, s->rgb);
            uint8_t *t = s->prev;           /* this row is the next one's "above" */
            s->prev = s->cur;
            s->cur = t;
            s->fill = 0;
        }
    }
    return PNG_OK;
}

/* Inflates n bytes of IDAT data. The window wraps: tinfl gets the free part up to its end each time. */
static png_status_t feed(state_t *s, const uint8_t *p, size_t n)
{
    while (!s->z_done) {
        size_t in_n = n, out_n = TINFL_LZ_DICT_SIZE - s->win_pos;
        tinfl_status st = tinfl_decompress(&s->inf, p, &in_n, s->window, s->window + s->win_pos, &out_n,
                                           TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_HAS_MORE_INPUT);
        p += in_n;
        n -= in_n;
        if (out_n) {
            png_status_t e = take(s, s->window + s->win_pos, out_n);
            if (e != PNG_OK) return e;
            s->win_pos = (s->win_pos + out_n) & (TINFL_LZ_DICT_SIZE - 1);
        }
        if (st < TINFL_STATUS_DONE) return PNG_ERR_CORRUPT;    /* bad data or Adler-32 mismatch */
        if (st == TINFL_STATUS_DONE) s->z_done = true;
        else if (st == TINFL_STATUS_NEEDS_MORE_INPUT && !n) break;   /* wait for the next piece */
        else if (!in_n && !out_n && st != TINFL_STATUS_HAS_MORE_OUTPUT) return PNG_ERR_CORRUPT;   /* no progress */
    }
    return PNG_OK;   /* bytes after the end of the zlib stream are ignored */
}

/* Skips n bytes of the source */
static png_status_t skip(state_t *s, const png_io_t *io, size_t n)
{
    if (io->skip) {
        int r = io->skip(io->ctx, n);
        return r == 0 ? PNG_OK : r == PNG_IO_END ? PNG_ERR_CORRUPT : PNG_ERR_IO;
    }
    while (n) {
        size_t k = n < IN_BUF ? n : IN_BUF;
        png_status_t e = rd(io, s->in, k);
        if (e != PNG_OK) return e;
        n -= k;
    }
    return PNG_OK;
}

/* Reads a chunk's CRC and compares it with the one computed over its type and data */
static png_status_t check_crc(const png_io_t *io, uint32_t crc)
{
    uint8_t b[4];
    png_status_t e = rd(io, b, 4);
    if (e != PNG_OK) return e;
    return be32(b) == crc ? PNG_OK : PNG_ERR_CORRUPT;
}

/* The chunk loop after IHDR */
static png_status_t run(state_t *s, const png_io_t *io)
{
    const png_header_t *h = s->h;
    for (;;) {
        uint8_t ch[8];
        png_status_t e = rd(io, ch, 8);
        if (e != PNG_OK) return e;
        uint32_t len = be32(ch);
        const uint8_t *type = ch + 4;
        if (len > MAX_CHUNK) return PNG_ERR_CORRUPT;
        uint32_t crc = crc_update(s->crc_table, 0, type, 4);

        if (!memcmp(type, "IDAT", 4)) {
            if (h->color_type == 3 && !s->pal_n) return PNG_ERR_CORRUPT;   /* PLTE must come first */
            for (uint32_t left = len; left;) {
                size_t k = left < IN_BUF ? left : IN_BUF;
                if ((e = rd(io, s->in, k)) != PNG_OK) return e;
                crc = crc_update(s->crc_table, crc, s->in, k);
                if ((e = feed(s, s->in, k)) != PNG_OK) return e;
                left -= (uint32_t)k;
            }
            if ((e = check_crc(io, crc)) != PNG_OK) return e;
        } else if (!memcmp(type, "PLTE", 4)) {
            if (!len || len % 3 || len > 768) return PNG_ERR_CORRUPT;
            if ((e = rd(io, s->in, len)) != PNG_OK) return e;
            if ((e = check_crc(io, crc_update(s->crc_table, crc, s->in, len))) != PNG_OK) return e;
            s->pal_n = len / 3;
            for (unsigned i = 0; i < s->pal_n; i++) {
                memcpy(s->pal[i], s->in + 3 * i, 3);
                s->pal[i][3] = 255;
            }
        } else if (!memcmp(type, "tRNS", 4)) {
            /* Palette: one alpha per entry (at most as many as entries); grey: one 16-bit key; RGB: three.
             * Not allowed with an alpha channel (lodepng refuses it too). */
            bool ok = h->color_type == 3 ? len <= s->pal_n : h->color_type == 0 ? len == 2 : h->color_type == 2 && len == 6;
            if (!ok) return PNG_ERR_CORRUPT;
            if ((e = rd(io, s->in, len)) != PNG_OK) return e;
            if ((e = check_crc(io, crc_update(s->crc_table, crc, s->in, len))) != PNG_OK) return e;
            if (h->color_type == 3) {
                for (unsigned i = 0; i < len; i++) s->pal[i][3] = s->in[i];
            } else {
                for (unsigned i = 0; i < len / 2; i++) s->key[i] = (uint16_t)(s->in[2 * i] << 8 | s->in[2 * i + 1]);
                s->have_key = true;
            }
        } else if (!memcmp(type, "IEND", 4)) {
            if ((e = skip(s, io, len + 4)) != PNG_OK) return e;
            /* Complete only if the zlib stream ended and gave every row */
            return s->z_done && s->y == h->height ? PNG_OK : PNG_ERR_CORRUPT;
        } else if (!(type[0] & 0x20)) {
            return PNG_ERR_CORRUPT;   /* an unknown critical chunk (upper-case first letter), or a second IHDR */
        } else {
            if ((e = skip(s, io, (size_t)len + 4)) != PNG_OK) return e;   /* ancillary: data and CRC unread */
        }
    }
}

png_status_t png_stream_rows(const png_io_t *io, const png_header_t *h, png_row_cb_t row, void *user)
{
    if (h->interlace) return PNG_ERR_INTERLACED;
    unsigned bits = channels_of(h->color_type) * h->depth;
    uint64_t stride = ((uint64_t)h->width * bits + 7) / 8;
    if (!bits || stride > MAX_ROW_BYTES) return PNG_ERR_NO_MEMORY;

    state_t *s = PNG_ALLOC(sizeof(state_t));
    uint8_t *rows = PNG_ALLOC(2 * ((size_t)stride + 1));
    uint8_t *rgb = PNG_ALLOC((size_t)h->width * 3);
    png_status_t e = PNG_ERR_NO_MEMORY;
    if (s && rows && rgb) {
        memset(s, 0, sizeof(*s));
        tinfl_init(&s->inf);
        crc_make_table(s->crc_table);
        s->h = h;
        s->stride = (size_t)stride;
        s->bpp = bits >= 8 ? bits / 8 : 1;
        s->cur = rows;
        s->prev = rows + s->stride + 1;
        memset(s->prev, 0, s->stride + 1);   /* the row above the first one is all zeros */
        s->rgb = rgb;
        s->row = row;
        s->user = user;
        e = run(s, io);
    }
    PNG_FREE(rgb);
    PNG_FREE(rows);
    PNG_FREE(s);
    return e;
}
