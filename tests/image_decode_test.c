/* Host test for src/image/image_decode.c (with png_stream.c and the vendored miniz inflater for non-interlaced
 * PNG), built with LVGL's real lodepng.c (interlaced PNG) and small stand-ins for the few LVGL functions
 * lodepng calls (tests/lvgl_stubs.c). Fixtures come from tests/gen_image_fixtures.py.
 * Run with tests/png_stream_test.sh (from the repository root, after a firmware build has fetched
 * managed_components), which builds this test and tests/png_stream_test.c under ASan/UBSan. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "image_decode.h"
#include "image_fixtures.h"

/* ---------------------------------------------------------------- helpers */

static uint16_t rgb565(unsigned r, unsigned g, unsigned b)
{
    return (uint16_t)((r & 0xf8) << 8 | (g & 0xfc) << 3 | b >> 3);
}

#define DECODE(fixture, mw, mh, img) image_decode_mem(fixture, sizeof(fixture), mw, mh, img)

/* Decodes a fixture with a box large enough to keep its size, and checks the pixel row against `want` */
static void expect_pixels(const uint8_t *data, size_t size, unsigned w, unsigned h, const uint16_t *want)
{
    image_rgb565_t img;
    image_err_t err = image_decode_mem(data, size, 1000, 1000, &img);
    if (err != IMAGE_OK) fprintf(stderr, "decode failed: %s\n", image_err_text(err));
    assert(err == IMAGE_OK);
    assert(img.width == w && img.height == h && img.src_width == w && img.src_height == h);
    for (unsigned i = 0; i < w * h; i++) {
        if (img.pixels[i] != want[i]) {
            fprintf(stderr, "pixel %u: got %04x want %04x\n", i, img.pixels[i], want[i]);
            assert(0);
        }
    }
    image_free(&img);
}
#define EXPECT(fixture, w, h, ...) do { \
        const uint16_t want_[] = {__VA_ARGS__}; \
        expect_pixels(fixture, sizeof(fixture), w, h, want_); \
    } while (0)

/* The pattern drawn by gen_image_fixtures.py */
static void expect_pattern(const uint8_t *data, size_t size)
{
    uint16_t want[13 * 11];
    for (unsigned y = 0; y < 11; y++)
        for (unsigned x = 0; x < 13; x++)
            want[y * 13 + x] = rgb565((x * 37) & 0xff, (y * 53) & 0xff, (x * y * 11) & 0xff);
    expect_pixels(data, size, 13, 11, want);
}

/* ---------------------------------------------------------------- tests */

/* Alpha is blended over black: half-transparent green is half as bright, transparent is black */
static void png_rgba_blends_over_black(void)
{
    EXPECT(png_rgba, 4, 1, rgb565(255, 0, 0), rgb565(0, 128, 0), 0, 0xffff);
}

/* Palette entries take their alpha from tRNS; entries past the tRNS list are opaque */
static void png_palette_with_trns(void)
{
    EXPECT(png_palette, 4, 1, 0, rgb565(255, 255, 0), rgb565(64, 64, 64), rgb565(0, 0, 255));
    EXPECT(png_palette2, 4, 1, rgb565(0, 0, 255), rgb565(0, 255, 0), rgb565(255, 0, 0), 0);
}

/* Adam7 interlacing and row filters reassemble to the same picture */
static void png_interlaced_and_filtered(void)
{
    expect_pattern(png_interlaced, sizeof(png_interlaced));
    expect_pattern(png_sub_filter, sizeof(png_sub_filter));
}

static void png_greyscale(void)
{
    EXPECT(png_grey8, 3, 1, 0, rgb565(128, 128, 128), 0xffff);
    EXPECT(png_grey_key, 3, 1, 0xffff, 0, rgb565(128, 128, 128));     /* key colour becomes transparent */
    EXPECT(png_grey2, 4, 1, 0, rgb565(85, 85, 85), rgb565(170, 170, 170), 0xffff);
    EXPECT(png_grey_alpha, 2, 1, 0xffff, 0);
}

/* 16-bit-per-channel files are streamed (png_stream.c keeps the high byte of each sample). Interlaced ones go
 * to LVGL's lodepng, which has no 16-bit support: those are reported as unsupported. */
static void png_16bit(void)
{
    EXPECT(png_grey16, 3, 1, 0xffff, rgb565(0x12, 0x12, 0x12), rgb565(0x80, 0x80, 0x80));
    EXPECT(png_rgb16, 2, 1, rgb565(255, 0, 0), rgb565(0, 255, 0));
    image_rgb565_t img;
    assert(DECODE(png_rgb16_interlaced, 100, 100, &img) == IMAGE_ERR_UNSUPPORTED);
    assert(!img.pixels);
}

/* Downscaling averages whole blocks and keeps the aspect ratio */
static void png_downscales_to_fit(void)
{
    image_rgb565_t img;
    assert(DECODE(png_blocks, 2, 2, &img) == IMAGE_OK);
    assert(img.width == 2 && img.height == 2 && img.src_width == 4);
    assert(img.pixels[0] == rgb565(255, 0, 0) && img.pixels[1] == rgb565(0, 255, 0));
    assert(img.pixels[2] == rgb565(0, 0, 255) && img.pixels[3] == 0xffff);
    image_free(&img);

    assert(DECODE(png_avg, 1, 1, &img) == IMAGE_OK);
    assert(img.width == 1 && img.height == 1 && img.pixels[0] == rgb565(128, 128, 128));
    image_free(&img);

    assert(DECODE(png_wide, 4, 4, &img) == IMAGE_OK);
    assert(img.width == 4 && img.height == 2);
    for (int i = 0; i < 8; i++) assert(img.pixels[i] == rgb565(255, 0, 0));
    image_free(&img);
}

/* Oversized headers are refused (with the size reported) before any decoding; damaged data is an error.
 * 4000x4000 is too many pixels only for the interlaced (lodepng) path; streamed, the header-only file is
 * merely missing its image data. */
static void png_too_big_and_corrupt(void)
{
    image_rgb565_t img;
    assert(DECODE(png_too_wide, 360, 360, &img) == IMAGE_ERR_TOO_BIG);
    assert(img.src_width == 20000 && img.src_height == 10 && !img.pixels);
    assert(DECODE(png_too_many_interlaced, 360, 360, &img) == IMAGE_ERR_TOO_BIG);
    assert(img.src_width == 4000 && !img.pixels);
    assert(DECODE(png_too_many, 360, 360, &img) == IMAGE_ERR_CORRUPT);
    assert(img.src_width == 4000 && img.src_height == 4000 && !img.pixels);
    assert(DECODE(png_truncated, 360, 360, &img) == IMAGE_ERR_CORRUPT);
    const uint8_t junk[] = {1, 2, 3, 4};
    assert(DECODE(junk, 360, 360, &img) == IMAGE_ERR_FORMAT);
}

static void bmp_formats(void)
{
    EXPECT(bmp24, 3, 2, rgb565(255, 0, 0), rgb565(0, 255, 0), rgb565(0, 0, 255), 0xffff, 0, rgb565(255, 0, 0));
    EXPECT(bmp8, 3, 1, rgb565(0, 0, 255), rgb565(255, 0, 0), rgb565(0, 255, 0));
    EXPECT(bmp1_top, 9, 2, 0xffff, 0, 0xffff, 0, 0xffff, 0, 0xffff, 0, 0xffff,
           0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff);
    EXPECT(bmp32_masks, 2, 1, rgb565(255, 0, 0), rgb565(0, 0, 255));
    EXPECT(bmp16, 2, 1, rgb565(255, 0, 0), rgb565(0, 255, 0));
    image_rgb565_t img;
    assert(image_decode_mem(bmp24, 40, 360, 360, &img) == IMAGE_ERR_CORRUPT);   /* truncated */
}

/* Every truncated prefix of a file fails cleanly (run under -fsanitize=address to catch overreads) */
static void truncation_never_overreads(void)
{
    const struct { const uint8_t *data; size_t size; } files[] = {
        {png_interlaced, sizeof(png_interlaced)}, {png_palette, sizeof(png_palette)},
        {png_sub_filter, sizeof(png_sub_filter)}, {png_grey16, sizeof(png_grey16)},
        {bmp24, sizeof(bmp24)}, {bmp1_top, sizeof(bmp1_top)}, {bmp32_masks, sizeof(bmp32_masks)}};
    for (size_t f = 0; f < sizeof(files) / sizeof(files[0]); f++) {
        for (size_t n = 0; n < files[f].size; n++) {
            uint8_t *copy = malloc(n ? n : 1);      /* exact-size copy so ASan sees any read past the end */
            memcpy(copy, files[f].data, n);
            image_rgb565_t img;
            assert(image_decode_mem(copy, n, 360, 360, &img) != IMAGE_OK && !img.pixels);
            free(copy);
        }
    }
}

/* The file path: PNG is streamed (interlaced: loaded after the header check), BMP is read row by row */
static void decodes_files(void)
{
    const char *path = "image_decode_test.tmp";
    image_rgb565_t img;
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(png_blocks, 1, sizeof(png_blocks), f) == sizeof(png_blocks));
    fclose(f);
    assert(image_decode_file(path, 2, 2, &img) == IMAGE_OK && img.width == 2 && img.pixels[3] == 0xffff);
    image_free(&img);

    f = fopen(path, "wb");
    assert(f && fwrite(bmp24, 1, sizeof(bmp24), f) == sizeof(bmp24));
    fclose(f);
    assert(image_decode_file(path, 360, 360, &img) == IMAGE_OK && img.width == 3 && img.height == 2);
    assert(img.pixels[0] == rgb565(255, 0, 0) && img.pixels[5] == rgb565(255, 0, 0));
    image_free(&img);

    f = fopen(path, "wb");
    assert(f && fwrite(png_too_many_interlaced, 1, sizeof(png_too_many_interlaced), f) == sizeof(png_too_many_interlaced));
    fclose(f);
    assert(image_decode_file(path, 360, 360, &img) == IMAGE_ERR_TOO_BIG && img.src_width == 4000);

    f = fopen(path, "wb");
    assert(f && fwrite(png_too_many, 1, sizeof(png_too_many), f) == sizeof(png_too_many));
    fclose(f);
    assert(image_decode_file(path, 360, 360, &img) == IMAGE_ERR_CORRUPT && img.src_width == 4000);

    f = fopen(path, "wb");
    assert(f && fwrite(png_interlaced, 1, sizeof(png_interlaced), f) == sizeof(png_interlaced));
    fclose(f);
    assert(image_decode_file(path, 360, 360, &img) == IMAGE_OK && img.width == 13 && img.height == 11);
    image_free(&img);
    remove(path);
    assert(image_decode_file(path, 360, 360, &img) == IMAGE_ERR_IO);
}

int main(void)
{
    png_rgba_blends_over_black();
    png_palette_with_trns();
    png_interlaced_and_filtered();
    png_greyscale();
    png_16bit();
    png_downscales_to_fit();
    png_too_big_and_corrupt();
    bmp_formats();
    truncation_never_overreads();
    decodes_files();
    puts("image_decode_test: all passed");
    return 0;
}
