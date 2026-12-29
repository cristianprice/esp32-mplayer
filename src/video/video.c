/* Video playback engine. See video.h.
 *
 * Data flow:  SD file --(reader: raw MJPEG scanner, AVI chunk walker or MP4 sample iterator)-->
 *             in_buf (one compressed JPEG)
 *             --(hardware JPEG decoder, 2D-DMA)--> out_buf[0|1] (RGB565) --(video_take_frame)--> UI
 *
 * Buffer hand-over between the player task and the UI (LVGL) thread uses two indexes under a spinlock:
 *   shown   - buffer currently referenced by the display (never written by the decoder)
 *   pending - buffer decoded but not yet taken by the UI (never written either)
 * The decoder only writes the buffer that is neither, which with two buffers means it waits until the UI has
 * taken the previous frame. The UI polls often (every few ms), so this wait is short.
 */
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <inttypes.h>
#include <sys/stat.h>
#include <sys/types.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "driver/jpeg_decode.h"
#include "video.h"
#include "mp4.h"
#include "power.h"

#define TAG "video"

#define MAX_FRAME_BYTES   (384 * 1024)            /* largest compressed picture accepted */
#define STREAM_BUF_BYTES  (2 * MAX_FRAME_BYTES)   /* raw MJPEG scan window: always holds a whole picture */
#define READ_CHUNK        (64 * 1024)             /* SD read size when refilling the scan window */
#define MAX_OUT_PIXELS    (1024 * 1024)           /* refuse absurd picture sizes (4 MB of RGB565 per buffer) */
#define DECODE_TIMEOUT_MS 200
#define TASK_STACK        6144
#define TASK_PRIO         4                       /* below the audio task (6) so music never stutters */
#define MAX_DROP_RUN      4                       /* after this many skipped pictures in a row, show one anyway */
#define MIN_FPS 1
#define MAX_FPS 60

typedef enum { FMT_MJPEG, FMT_AVI, FMT_MP4 } container_t;

/* ---- shared state (task <-> API callers), guarded by lock ---- */
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static volatile video_state_t state = VIDEO_IDLE;
static volatile bool stop_req;          /* video_close() asks the task to exit */
static TaskHandle_t task;
static SemaphoreHandle_t exited;        /* given by the task just before it deletes itself */
static int shown = -1;                  /* see the header comment */
static int pending = -1;

/* ---- owned by the player task while it runs ---- */
static jpeg_decoder_handle_t decoder;   /* hardware engine: created once and kept */
static FILE *fp;
static container_t fmt;
static uint32_t frame_us;               /* frame period in microseconds (MP4: the average) */
static uint32_t cur_us;                 /* how long the picture just read stays on screen */
static char err_text[200];              /* video_error_text(); written by video_open() only */

static uint8_t *in_buf;                 /* one compressed picture, DMA-readable */
static size_t in_cap;

static uint8_t *sbuf;                   /* raw MJPEG: scan window over the file */
static size_t s_len, s_pos;             /* bytes in the window / scan position */
static bool s_eof;

static long movi_end;                   /* AVI: file offset where the 'movi' list (the frames) ends */

static mp4_file_t mp4;                  /* MP4: tracks found in 'moov' (mp4.io reads through fp) */
static mp4_iter_t mp4_it;               /* MP4: video sample iterator; its table windows are in PSRAM */

static uint8_t *out_buf[2];             /* decoded pictures (RGB565), DMA-writable */
static size_t out_cap;                  /* allocated size of each */
static video_frame_t out_info[2];       /* size/stride of the picture in each buffer */

/* ------------------------------------------------------------------ helpers */

static uint32_t le32(const uint8_t *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool is_fourcc(const uint8_t *p, const char *s)
{
    return memcmp(p, s, 4) == 0;
}

static bool has_ext(const char *name, const char *ext)
{
    const char *dot = strrchr(name, '.');
    return dot && !strcasecmp(dot + 1, ext);
}

bool video_is_supported(const char *name)
{
    return has_ext(name, "avi") || has_ext(name, "mjpeg") || has_ext(name, "mjpg") || has_ext(name, "mp4") ||
           has_ext(name, "mov") || has_ext(name, "m4v");
}

const char *video_error_text(void)
{
    return err_text[0] ? err_text : NULL;
}

static void set_state(video_state_t s)
{
    portENTER_CRITICAL(&lock);
    state = s;
    portEXIT_CRITICAL(&lock);
    power_activity(POWER_ACT_VIDEO, s != VIDEO_IDLE);   /* full CPU speed, no light sleep while a clip is open */
}

/* Frees everything allocated for one playback (the decoder engine itself is kept for the next one). */
static void free_buffers(void)
{
    mp4_iter_free(&mp4_it);
    if (fp) fclose(fp);
    fp = NULL;
    free(in_buf);
    free(sbuf);
    free(out_buf[0]);
    free(out_buf[1]);
    in_buf = sbuf = out_buf[0] = out_buf[1] = NULL;
    in_cap = out_cap = 0;
    memset(out_info, 0, sizeof(out_info));
}

/* ------------------------------------------------------------------ raw MJPEG reader */

/* Finds the next complete picture (SOI 0xFFD8 ... EOI 0xFFD9) in the file and copies it to in_buf.
 * The scan window is refilled from the file as needed; data before the picture is discarded.
 * Returns 1 with *len set, 0 at end of file, -1 on a read error. */
static int mjpeg_next(size_t *len)
{
    for (;;) {
        size_t soi = SIZE_MAX, eoi = SIZE_MAX;
        for (size_t i = s_pos; i + 1 < s_len; i++) {
            if (sbuf[i] == 0xFF && sbuf[i + 1] == 0xD8) {
                soi = i;
                break;
            }
        }
        if (soi != SIZE_MAX) {
            for (size_t i = soi + 2; i + 1 < s_len; i++) {
                if (sbuf[i] == 0xFF && sbuf[i + 1] == 0xD9) {
                    eoi = i + 2;
                    break;
                }
            }
        }
        if (eoi != SIZE_MAX) {
            size_t n = eoi - soi;
            s_pos = eoi;
            if (n > in_cap) {
                ESP_LOGW(TAG, "picture of %u bytes is too large, skipped", (unsigned)n);
                continue;
            }
            memcpy(in_buf, sbuf + soi, n);
            *len = n;
            return 1;
        }
        if (s_eof) return 0;

        /* Not a whole picture in the window yet: drop what is already consumed (keeping the partial picture,
         * or the last byte in case it is the 0xFF of a marker split across reads), then read more. */
        size_t keep = soi != SIZE_MAX ? soi : (s_len > s_pos ? s_len - 1 : s_len);
        memmove(sbuf, sbuf + keep, s_len - keep);
        s_len -= keep;
        s_pos = 0;
        if (s_len == STREAM_BUF_BYTES) {
            ESP_LOGW(TAG, "no picture end within %u bytes, skipping data", (unsigned)STREAM_BUF_BYTES);
            s_len = 0;
        }
        size_t want = STREAM_BUF_BYTES - s_len;
        if (want > READ_CHUNK) want = READ_CHUNK;
        size_t got = fread(sbuf + s_len, 1, want, fp);
        if (got == 0) {
            if (ferror(fp)) return -1;
            s_eof = true;
        }
        s_len += got;
    }
}

/* ------------------------------------------------------------------ AVI reader */

/* Walks the RIFF header: takes the frame period from the main header ('avih' inside LIST 'hdrl') and stops at
 * the start of LIST 'movi', which holds the stream chunks. Index ('idx1') and other chunks are not needed
 * because frames are read in file order. */
static esp_err_t avi_open(void)
{
    uint8_t h[12];
    if (fread(h, 1, 12, fp) != 12 || !is_fourcc(h, "RIFF") || !is_fourcc(h + 8, "AVI ")) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    for (;;) {
        if (fread(h, 1, 8, fp) != 8) return ESP_ERR_NOT_FOUND;   /* no 'movi' list */
        uint32_t size = le32(h + 4);
        if (!is_fourcc(h, "LIST")) {
            fseek(fp, size + (size & 1), SEEK_CUR);              /* chunks are padded to an even size */
            continue;
        }
        if (fread(h + 8, 1, 4, fp) != 4) return ESP_ERR_NOT_FOUND;
        long content = ftell(fp);                                /* first byte after the list type */
        if (is_fourcc(h + 8, "movi")) {
            movi_end = content + size - 4;
            return ESP_OK;
        }
        if (is_fourcc(h + 8, "hdrl")) {
            /* 'avih' comes first in 'hdrl'; its first field (dwMicroSecPerFrame) is the frame period */
            uint8_t a[12];
            if (fread(a, 1, 12, fp) == 12 && is_fourcc(a, "avih") && le32(a + 8)) frame_us = le32(a + 8);
        }
        fseek(fp, content + size - 4 + (size & 1), SEEK_SET);
    }
}

/* Reads the next video chunk ('##dc', a compressed picture) into in_buf, skipping audio and other chunks.
 * Returns 1 with *len set (0 = empty chunk, meaning "repeat the previous picture"), 0 at the end, -1 on error. */
static int avi_next(size_t *len)
{
    uint8_t c[8];
    while (ftell(fp) + 8 <= movi_end) {
        if (fread(c, 1, 8, fp) != 8) return 0;
        uint32_t size = le32(c + 4);
        if (is_fourcc(c, "LIST")) {          /* 'rec ' groups: step inside by skipping just the list type */
            fseek(fp, 4, SEEK_CUR);
            continue;
        }
        if (c[2] == 'd' && c[3] == 'c') {
            if (size == 0) {
                *len = 0;
                return 1;
            }
            if (size <= in_cap) {
                if (fread(in_buf, 1, size, fp) != size) return ferror(fp) ? -1 : 0;
                if (size & 1) fseek(fp, 1, SEEK_CUR);
                *len = size;
                return 1;
            }
            ESP_LOGW(TAG, "picture of %u bytes is too large, skipped", (unsigned)size);
        }
        fseek(fp, size + (size & 1), SEEK_CUR);
    }
    return 0;
}

/* ------------------------------------------------------------------ MP4 / MOV reader */

/* mp4_io_t read callback over fp. Offsets are 64-bit in the file format; if this C library's off_t is only
 * 32-bit, data beyond 2 GB cannot be reached: the read fails (playback stops with an error) instead of the
 * offset wrapping around to the wrong place. */
static int mp4_read_at(void *ctx, uint64_t off, void *buf, size_t len)
{
    if (sizeof(off_t) < 8 && off + len > (uint64_t)INT32_MAX) return -1;
    if (fseeko(fp, (off_t)off, SEEK_SET)) return -1;
    return fread(buf, 1, len, fp) == len ? 0 : -1;
}

/* Fills err_text for a file mp4_open() refused, naming the codec when that is the reason */
static void mp4_explain(mp4_err_t e)
{
    if (e == MP4_ERR_CODEC) {
        snprintf(err_text, sizeof(err_text), "MP4 with %s isn't supported - convert to MJPEG:\n" VIDEO_CONVERT_CMD,
                 mp4.video.codec_name);
    } else if (e == MP4_ERR_FRAGMENTED || e == MP4_ERR_NO_VIDEO) {
        snprintf(err_text, sizeof(err_text), "Cannot play: %s.\nConvert it to MJPEG:\n" VIDEO_CONVERT_CMD,
                 mp4_err_str(e));
    }
}

/* Parses the index ('moov') and prepares the video sample iterator. The frame period shown by video_fps()
 * is the track's average; pacing uses each sample's own duration (mp4_next sets cur_us). */
static esp_err_t mp4_open_file(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0) return ESP_ERR_NOT_FOUND;
    /* This C library's off_t is 32-bit, so FAT files of 2-4 GB show a negative size and cannot be seeked
     * past 2 GB. Refuse them up front with a clear message rather than failing somewhere in the middle. */
    if (st.st_size < 0 || (sizeof(off_t) < 8 && (uint64_t)st.st_size > INT32_MAX)) {
        snprintf(err_text, sizeof(err_text), "Video files over 2 GB can't be played.\nSplit or re-encode it:\n"
                 VIDEO_CONVERT_CMD);
        ESP_LOGE(TAG, "MP4 larger than 2 GB");
        return ESP_ERR_INVALID_SIZE;
    }
    mp4_io_t io = {.read_at = mp4_read_at, .ctx = NULL, .size = (uint64_t)st.st_size};
    mp4_err_t e = mp4_open(&mp4, &io);
    if (e != MP4_OK) {
        ESP_LOGE(TAG, "MP4: %s%s%s", mp4_err_str(e), e == MP4_ERR_CODEC ? ": " : "",
                 e == MP4_ERR_CODEC ? mp4.video.codec_name : "");
        mp4_explain(e);
        return e == MP4_ERR_NO_MEM ? ESP_ERR_NO_MEM : e == MP4_ERR_CODEC ? ESP_ERR_NOT_SUPPORTED
                                                                          : ESP_ERR_INVALID_RESPONSE;
    }
    const mp4_track_t *v = &mp4.video;
    if (v->sample_count && v->duration) {
        frame_us = (uint32_t)(v->duration * 1000000 / v->timescale / v->sample_count);
    }
    ESP_LOGI(TAG, "MP4: %s '%s' %ux%u, %" PRIu32 " frames%s", v->codec_name, v->fourcc, v->width, v->height,
             v->sample_count, v->co64 ? ", 64-bit offsets" : "");
    if (mp4.audio.present) {
        ESP_LOGI(TAG, "MP4 audio track (not played yet): %s, %" PRIu32 " Hz, %u ch", mp4.audio.codec_name,
                 mp4.audio.sample_rate, mp4.audio.channels);
    }
    return mp4_iter_init(&mp4_it, &mp4.io, v) == MP4_OK ? ESP_OK : ESP_ERR_NO_MEM;
}

/* Reads the next video sample into in_buf. Same contract as avi_next(): 1 with *len (0 = keep showing the
 * previous picture, also used for a picture too large for in_buf so the timing stays right), 0 at the end,
 * -1 on a read error. */
static int mp4_next(size_t *len)
{
    mp4_sample_t s;
    int r = mp4_iter_next(&mp4_it, &s);
    if (r <= 0) return r;
    uint64_t us = (uint64_t)s.duration * 1000000 / mp4.video.timescale;
    cur_us = us ? (us > 1000000 / MIN_FPS ? 1000000 / MIN_FPS : (uint32_t)us) : frame_us;
    *len = 0;
    if (s.size == 0) return 1;
    if (s.size > in_cap) {
        ESP_LOGW(TAG, "picture of %" PRIu32 " bytes is too large, skipped", s.size);
        return 1;
    }
    if (mp4_read_at(NULL, s.offset, in_buf, s.size)) return -1;
    *len = s.size;
    return 1;
}

/* ------------------------------------------------------------------ decoding */

/* Decodes in_buf (len bytes) into out_buf[dst]. The output buffers are allocated on the first picture, sized
 * for it; a later picture needing more room is rejected (videos keep one size throughout). */
static esp_err_t decode(size_t len, int dst)
{
    jpeg_decode_picture_info_t pic;
    esp_err_t err = jpeg_decoder_get_info(in_buf, len, &pic);
    if (err != ESP_OK) return err;

    /* The hardware writes whole blocks (MCUs): 16 px wide for 4:2:0 and 4:2:2 chroma subsampling, 16 px high
     * for 4:2:0, otherwise 8 px. Rows in the output are therefore padded_w pixels long. */
    uint32_t bw = 8, bh = 8;
    if (pic.sample_method == JPEG_DOWN_SAMPLING_YUV420) bw = bh = 16;
    else if (pic.sample_method == JPEG_DOWN_SAMPLING_YUV422) bw = 16;
    uint32_t pw = (pic.width + bw - 1) / bw * bw, ph = (pic.height + bh - 1) / bh * bh;
    size_t need = (size_t)pw * ph * 2;

    if (!out_buf[0]) {
        if (pw * ph > MAX_OUT_PIXELS) {
            ESP_LOGE(TAG, "%" PRIu32 "x%" PRIu32 " pictures are too large", pic.width, pic.height);
            return ESP_ERR_INVALID_SIZE;
        }
        jpeg_decode_memory_alloc_cfg_t mc = {.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER};
        size_t got0 = 0, got1 = 0;
        out_buf[0] = jpeg_alloc_decoder_mem(need, &mc, &got0);
        out_buf[1] = jpeg_alloc_decoder_mem(need, &mc, &got1);
        if (!out_buf[0] || !out_buf[1]) return ESP_ERR_NO_MEM;
        out_cap = got0 < got1 ? got0 : got1;
        ESP_LOGI(TAG, "%" PRIu32 "x%" PRIu32 " pictures, %.1f fps", pic.width, pic.height, 1e6f / frame_us);
    } else if (need > out_cap) {
        ESP_LOGE(TAG, "picture size changed to %" PRIu32 "x%" PRIu32, pic.width, pic.height);
        return ESP_ERR_INVALID_SIZE;
    }

    jpeg_decode_cfg_t cfg = {
        .output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
        .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,     /* little-endian RGB565, what LVGL renders from */
        .conv_std = JPEG_YUV_RGB_CONV_STD_BT601,         /* the JFIF standard */
    };
    uint32_t out_size = 0;
    err = jpeg_decoder_process(decoder, &cfg, in_buf, len, out_buf[dst], out_cap, &out_size);
    if (err != ESP_OK) return err;

    video_frame_t *f = &out_info[dst];
    f->data = out_buf[dst];
    f->width = pic.width;
    f->height = pic.height;
    f->stride = out_size / ph;                            /* = padded width * 2 */
    f->size = out_size;
    f->index = dst;
    return ESP_OK;
}

/* ------------------------------------------------------------------ player task */

/* Waits until a buffer is free for the decoder (neither on screen nor waiting for the UI) and returns its
 * index, or -1 if a stop was requested meanwhile. */
static int wait_free_buffer(void)
{
    for (;;) {
        if (stop_req) return -1;
        portENTER_CRITICAL(&lock);
        int idx = -1;
        if (pending < 0) idx = shown == 0 ? 1 : 0;
        portEXIT_CRITICAL(&lock);
        if (idx >= 0) return idx;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
}

static void player_task(void *arg)
{
    int64_t due = esp_timer_get_time();      /* when the next picture should appear */
    unsigned shown_frames = 0, dropped = 0, drop_run = 0;

    while (!stop_req) {
        /* Paused: hold the current picture, then restart pacing from "now" so the video does not rush. */
        if (state == VIDEO_PAUSED) {
            vTaskDelay(pdMS_TO_TICKS(20));
            due = esp_timer_get_time();
            continue;
        }

        size_t len = 0;
        cur_us = frame_us;                   /* MP4 samples carry their own duration: mp4_next() sets it */
        int r = fmt == FMT_AVI ? avi_next(&len) : fmt == FMT_MP4 ? mp4_next(&len) : mjpeg_next(&len);
        if (r <= 0) {
            set_state(r == 0 ? VIDEO_ENDED : VIDEO_ERROR);
            break;
        }

        /* Behind schedule by more than a frame (slow SD read or a big picture): skip decoding this one to
         * catch up. Reading still happens, decoding is what is saved. If even reading cannot keep up, skipping
         * would never end, so after a few skips one picture is shown and the schedule restarts from now. */
        int64_t now = esp_timer_get_time();
        if (len == 0) {
            due += cur_us;
            continue;
        }
        if (now > due + frame_us) {
            if (++drop_run < MAX_DROP_RUN) {
                dropped++;
                due += cur_us;
                continue;
            }
            due = now;
        }
        drop_run = 0;

        int dst = wait_free_buffer();
        if (dst < 0) break;
        esp_err_t err = decode(len, dst);
        if (err != ESP_OK) {
            /* A single corrupt picture is skipped; failing on the very first one means we cannot play this */
            ESP_LOGW(TAG, "decode failed: %s", esp_err_to_name(err));
            if (!out_info[0].data && !out_info[1].data) {
                set_state(VIDEO_ERROR);
                break;
            }
            due += cur_us;
            continue;
        }

        /* Hold the picture back until its time, then publish it */
        now = esp_timer_get_time();
        if (due > now) vTaskDelay(pdMS_TO_TICKS((due - now) / 1000));
        portENTER_CRITICAL(&lock);
        pending = dst;
        portEXIT_CRITICAL(&lock);
        due += cur_us;
        shown_frames++;
    }
    ESP_LOGI(TAG, "stopped: %u frames shown, %u dropped", shown_frames, dropped);
    xSemaphoreGive(exited);
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ public API */

esp_err_t video_open(const char *path)
{
    video_close();
    err_text[0] = 0;
    if (!exited) exited = xSemaphoreCreateBinary();
    if (!decoder) {
        jpeg_decode_engine_cfg_t ec = {.timeout_ms = DECODE_TIMEOUT_MS};
        esp_err_t err = jpeg_new_decoder_engine(&ec, &decoder);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "no JPEG decoder: %s", esp_err_to_name(err));
            return err;
        }
    }

    fp = fopen(path, "rb");
    if (!fp) {
        ESP_LOGE(TAG, "cannot open %s", path);
        return ESP_ERR_NOT_FOUND;
    }
    setvbuf(fp, NULL, _IOFBF, 16 * 1024);    /* fewer, larger SD transfers for the small header reads */

    fmt = has_ext(path, "avi") ? FMT_AVI : has_ext(path, "mjpeg") || has_ext(path, "mjpg") ? FMT_MJPEG : FMT_MP4;
    frame_us = 1000000 / VIDEO_DEFAULT_FPS;
    s_len = s_pos = 0;
    s_eof = false;
    esp_err_t err = ESP_OK;
    if (fmt == FMT_AVI) {
        err = avi_open();
        if (err != ESP_OK) ESP_LOGE(TAG, "not a playable AVI: %s", esp_err_to_name(err));
    } else if (fmt == FMT_MP4) {
        err = mp4_open_file(path);
    } else {
        sbuf = heap_caps_malloc(STREAM_BUF_BYTES, MALLOC_CAP_SPIRAM);
        if (!sbuf) err = ESP_ERR_NO_MEM;
    }
    /* Keep the frame rate sane whatever the header says */
    if (frame_us < 1000000 / MAX_FPS) frame_us = 1000000 / MAX_FPS;
    if (frame_us > 1000000 / MIN_FPS) frame_us = 1000000 / MIN_FPS;

    jpeg_decode_memory_alloc_cfg_t mc = {.buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER};
    if (err == ESP_OK) {
        in_buf = jpeg_alloc_decoder_mem(MAX_FRAME_BYTES, &mc, &in_cap);
        if (!in_buf) err = ESP_ERR_NO_MEM;
    }
    if (err != ESP_OK) {
        free_buffers();
        return err;
    }

    shown = pending = -1;
    stop_req = false;
    set_state(VIDEO_PLAYING);
    if (xTaskCreatePinnedToCore(player_task, "video", TASK_STACK, NULL, TASK_PRIO, &task, 1) != pdPASS) {
        task = NULL;
        set_state(VIDEO_IDLE);
        free_buffers();
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "playing %s", path);
    return ESP_OK;
}

void video_close(void)
{
    if (task) {
        stop_req = true;
        xSemaphoreTake(exited, portMAX_DELAY);   /* the task notices within one read/decode (< ~200 ms) */
        task = NULL;
    }
    free_buffers();
    portENTER_CRITICAL(&lock);
    shown = pending = -1;
    portEXIT_CRITICAL(&lock);
    set_state(VIDEO_IDLE);
}

void video_pause(bool pause)
{
    portENTER_CRITICAL(&lock);
    if (pause && state == VIDEO_PLAYING) state = VIDEO_PAUSED;
    else if (!pause && state == VIDEO_PAUSED) state = VIDEO_PLAYING;
    portEXIT_CRITICAL(&lock);
}

video_state_t video_state(void)
{
    return state;
}

float video_fps(void)
{
    return state == VIDEO_IDLE || !frame_us ? 0 : 1e6f / frame_us;
}

bool video_take_frame(video_frame_t *out)
{
    bool got = false;
    portENTER_CRITICAL(&lock);
    if (pending >= 0) {
        *out = out_info[pending];
        shown = pending;
        pending = -1;
        got = true;
    }
    portEXIT_CRITICAL(&lock);
    return got;
}
