#include <stdbool.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "jpeg_decoder.h"
#include "src/libs/lodepng/lodepng.h"
#include "audio_art.h"
#include "id3_cover.h"

#define MAX_TAG_BYTES (4 * 1024 * 1024)
#define MAX_PNG_PIXELS (1024 * 1024)
#define COVER_EDGE 720

typedef struct {
    audio_art_t image;
    unsigned track_id;
    unsigned refs;
} cover_t;

static cover_t *published;
static portMUX_TYPE art_lock = portMUX_INITIALIZER_UNLOCKED;

const audio_art_t *audio_art_acquire(unsigned track_id)
{
    portENTER_CRITICAL(&art_lock);
    cover_t *cover = published;
    if (cover && cover->track_id == track_id) cover->refs++;
    else cover = NULL;
    portEXIT_CRITICAL(&art_lock);
    return cover ? &cover->image : NULL;
}

void audio_art_release(const audio_art_t *art)
{
    if (!art) return;
    cover_t *cover = (cover_t *)art;
    portENTER_CRITICAL(&art_lock);
    bool free_cover = --cover->refs == 0;
    portEXIT_CRITICAL(&art_lock);
    if (free_cover) {
        heap_caps_free(cover->image.pixels);
        heap_caps_free(cover);
    }
}

static void publish(cover_t *cover)
{
    portENTER_CRITICAL(&art_lock);
    cover_t *old = published;
    published = cover;
    portEXIT_CRITICAL(&art_lock);
    if (old) audio_art_release(&old->image);
}

void audio_art_clear(void)
{
    publish(NULL);
}

static unsigned be16(const uint8_t *p)
{
    return (unsigned)p[0] << 8 | p[1];
}

static bool jpeg_dimensions(const uint8_t *p, size_t size, unsigned *w, unsigned *h)
{
    size_t pos = 2;
    while (pos < size && p[pos++] == 0xff) {
        while (pos < size && p[pos] == 0xff) pos++;
        if (size - pos < 3) break;
        unsigned marker = p[pos++];
        unsigned length = be16(p + pos);
        if (length < 2 || length > size - pos || marker == 0xda || marker == 0xd9) break;
        if (marker == 0xc0 && length >= 8) {
            *h = be16(p + pos + 3);
            *w = be16(p + pos + 5);
            return *w && *h;
        }
        pos += length;
    }
    return false;
}

static bool decode_jpeg(id3_picture_t pic, audio_art_t *art)
{
    unsigned w, h, shift = 0;
    if (!jpeg_dimensions(pic.data, pic.size, &w, &h)) return false;
    while (shift < 3 && ((w >> shift) > COVER_EDGE || (h >> shift) > COVER_EDGE)) shift++;
    w >>= shift;
    h >>= shift;
    if (!w || !h || w > COVER_EDGE || h > COVER_EDGE) return false;
    esp_jpeg_image_cfg_t cfg = {
        .indata = pic.data, .indata_size = pic.size, .out_format = JPEG_IMAGE_FORMAT_RGB565,
        .out_scale = (esp_jpeg_image_scale_t)shift, .outbuf_size = w * h * 2,
    };
    cfg.outbuf = heap_caps_malloc(cfg.outbuf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!cfg.outbuf) return false;
    esp_jpeg_image_output_t info;
    if (esp_jpeg_decode(&cfg, &info) != ESP_OK) {
        heap_caps_free(cfg.outbuf);
        return false;
    }
    *art = (audio_art_t){.width = info.width, .height = info.height, .pixels = (uint16_t *)cfg.outbuf};
    return true;
}

static bool decode_png(id3_picture_t pic, audio_art_t *art)
{
    LodePNGState state;
    lodepng_state_init(&state);
    unsigned w = 0, h = 0;
    unsigned err = lodepng_inspect(&w, &h, &state, pic.data, pic.size);
    if (err || !w || !h || w > MAX_PNG_PIXELS / h) {
        lodepng_state_cleanup(&state);
        return false;
    }

    uint8_t *rgb = NULL;
    state.info_raw.colortype = LCT_RGB;
    state.info_raw.bitdepth = 8;
    state.decoder.read_text_chunks = 0;
    state.decoder.max_icc_size = 256 * 1024;
    /* Include row filters and byte padding for the seven possible interlace passes. */
    state.decoder.zlibsettings.max_output_size = (size_t)w * h * 8 + (size_t)h * 14;
    err = lodepng_decode(&rgb, &w, &h, &state, pic.data, pic.size);
    lodepng_state_cleanup(&state);
    if (err) {
        lv_free(rgb);
        return false;
    }
    unsigned longest = w > h ? w : h;
    unsigned ow = longest > COVER_EDGE ? w * COVER_EDGE / longest : w;
    unsigned oh = longest > COVER_EDGE ? h * COVER_EDGE / longest : h;
    if (!ow) ow = 1;
    if (!oh) oh = 1;
    uint16_t *pixels = heap_caps_malloc(ow * oh * sizeof(*pixels), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (pixels) {
        for (unsigned y = 0; y < oh; y++) {
            const uint8_t *row = rgb + (size_t)y * h / oh * w * 3;
            for (unsigned x = 0; x < ow; x++) {
                const uint8_t *p = row + (size_t)x * w / ow * 3;
                pixels[y * ow + x] = ((p[0] & 0xf8) << 8) | ((p[1] & 0xfc) << 3) | (p[2] >> 3);
            }
        }
    }
    lv_free(rgb);
    if (!pixels) return false;
    *art = (audio_art_t){.width = ow, .height = oh, .pixels = pixels};
    return true;
}

void audio_art_load(FILE *file, unsigned track_id)
{
    uint8_t header[10];
    id3_tag_t tag = {0};
    if (fread(header, 1, sizeof(header), file) == sizeof(header)) tag = id3_read_header(header);
    if (!tag.version) {
        rewind(file);
        return;
    }

    uint8_t *buf = tag.size && tag.size <= MAX_TAG_BYTES ?
                   heap_caps_malloc(tag.size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    if (buf && fread(buf, 1, tag.size, file) == tag.size) {
        id3_picture_t pic = id3_find_picture(buf, tag);
        if (pic.data) {
            audio_art_t art;
            if (pic.data[0] == 0xff ? decode_jpeg(pic, &art) : decode_png(pic, &art)) {
                cover_t *cover = heap_caps_malloc(sizeof(*cover), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
                if (cover) {
                    *cover = (cover_t){.image = art, .track_id = track_id, .refs = 1};
                    publish(cover);
                } else {
                    heap_caps_free(art.pixels);
                }
            }
        }
    }
    heap_caps_free(buf);
    size_t offset = sizeof(header) + tag.size + (tag.version == 4 && (tag.flags & 0x10) ? 10 : 0);
    if (fseek(file, offset, SEEK_SET) != 0) rewind(file);
}
