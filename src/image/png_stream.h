#pragma once
/*
 * Streaming PNG decoder: reads a PNG front to back through a read callback and hands out one row at a time as
 * 8-bit RGB (alpha blended over black), so a picture of any size can be shown scaled down with bounded memory.
 * image_decode.c feeds the rows into its box-filter scaler; nothing holds the whole picture.
 *
 * Handled: every non-interlaced PNG (PNG spec, ISO/IEC 15948): grey 1/2/4/8/16-bit, RGB 8/16, palette
 * 1/2/4/8 with tRNS alpha, grey + alpha 8/16, RGBA 8/16, tRNS colour keys; all five row filters; IDAT split
 * over any number of chunks. 16-bit samples are reduced to their high byte (as lodepng does). Interlaced
 * (Adam7) files are refused with PNG_ERR_INTERLACED: their rows arrive in seven passes, so they cannot be
 * scaled row by row; the caller decodes those another way.
 * Checks: chunk CRCs of the critical chunks (IHDR, PLTE, tRNS, IDAT), the zlib stream's Adler-32, that the
 * zlib stream holds exactly the expected rows, and that IEND follows. A truncated file is PNG_ERR_CORRUPT.
 * Ancillary chunks (text, ICC profile, Exif...) are skipped unread.
 *
 * Memory (PSRAM on the device, see PNG_ALLOC in png_stream.c): about 48 KB of decoder state (the inflater's
 * tables, its 32 KB window and a 4 KB input buffer), two rows in the file's own format and one RGB row:
 * for a 4000-pixel-wide RGBA picture about 48 + 2 * 16 + 12 = 92 KB, whatever its height. Nothing is kept
 * between calls.
 *
 * Tasks: plain functions with no shared state; one decode per call, on the caller's task. No ESP-IDF
 * dependency besides the allocator, so it is host-tested (tests/png_stream_test.sh).
 */
#include <stddef.h>
#include <stdint.h>

/* Byte source. read: exactly len bytes into buf; 0 on success, PNG_IO_END if the data ends first (a truncated
 * file), PNG_IO_ERROR on a read error. skip (may be NULL: then data is read and dropped): len bytes forward. */
#define PNG_IO_END    (-1)
#define PNG_IO_ERROR  (-2)
typedef struct {
    int (*read)(void *ctx, void *buf, size_t len);
    int (*skip)(void *ctx, size_t len);
    void *ctx;
} png_io_t;

typedef enum {
    PNG_OK = 0,
    PNG_ERR_FORMAT,        /* no PNG signature */
    PNG_ERR_CORRUPT,       /* damaged or truncated data, bad CRC, bad header values */
    PNG_ERR_INTERLACED,    /* Adam7: not decoded here (the header is valid) */
    PNG_ERR_NO_MEMORY,
    PNG_ERR_IO,            /* the byte source reported a read error */
} png_status_t;

/* IHDR fields */
typedef struct {
    uint32_t width, height;
    uint8_t depth;         /* bits per sample: 1, 2, 4, 8, 16 */
    uint8_t color_type;    /* 0 grey, 2 RGB, 3 palette, 4 grey + alpha, 6 RGBA */
    uint8_t interlace;     /* 0 none, 1 Adam7 */
} png_header_t;

/* Receives source row y (0 = top, in order): width pixels of R,G,B. The buffer is reused for the next row. */
typedef void (*png_row_cb_t)(void *user, uint32_t y, const uint8_t *rgb);

/* Reads the signature and the IHDR chunk (which must come first) and checks its values and CRC. */
png_status_t png_stream_header(const png_io_t *io, png_header_t *h);

/* Decodes the rest of the file (call right after png_stream_header() on the same source), calling row() once
 * per row. On an error after some rows, those rows have been delivered; the caller drops the result. */
png_status_t png_stream_rows(const png_io_t *io, const png_header_t *h, png_row_cb_t row, void *user);
