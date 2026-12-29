/* Video playback engine. See video.h.
 *
 * Data flow:  SD file --(reader: raw MJPEG scanner, AVI chunk walker or MP4 sample iterator)-->
 *             in_buf (one compressed JPEG)
 *             --(hardware JPEG decoder, 2D-DMA)--> out_buf[0|1] (RGB565) --(video_take_frame)--> UI
 *
 *             SD file --(second FILE handle: AVI '##wb' chunks or MP4 audio samples, read ahead)-->
 *             av_audio ring (PSRAM) --(audio task: decode, output)--> DAC / Bluetooth
 *
 * Sound and sync: the player task is also the producer of the sound track (av_audio.h). It reads the audio
 * packets with their own file handle and reader position, in bursts that keep about AV_AUDIO_AHEAD_MS queued,
 * so the picture reader is not made to seek back and forth for every frame. The audio clock is the master:
 * each picture has a presentation time (pts) and is shown when the clock reaches it, skipped (not decoded)
 * when the clock is already more than a frame past it, and held back when it is early. Without a running
 * audio clock (no sound track, not started yet, ended, failed, interrupted by the timer alarm) a wall clock
 * takes over from the last audio time, so the picture never jumps.
 *
 * Buffer hand-over between the player task and the UI (LVGL) thread uses two indexes under a spinlock:
 *   shown   - buffer currently referenced by the display (never written by the decoder)
 *   pending - buffer decoded but not yet taken by the UI (never written either)
 * The decoder only writes the buffer that is neither, which with two buffers means it waits until the UI has
 * taken the previous frame. The UI polls often (every few ms), so this wait is short.
 *
 * Memory: every buffer is PSRAM (pictures, scan window, MP4 table windows, the audio reader's stdio buffer, the
 * sound ring); the task stack is internal RAM because the task reads files (FATFS may touch flash).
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
#include "avi.h"
#include "mp4.h"
#include "av_audio.h"
#include "power.h"
#include "file_busy.h"

#define TAG "video"

#define MAX_FRAME_BYTES   (384 * 1024)            /* largest compressed picture accepted */
#define STREAM_BUF_BYTES  (2 * MAX_FRAME_BYTES)   /* raw MJPEG scan window: always holds a whole picture */
#define READ_CHUNK        (64 * 1024)             /* SD read size when refilling the scan window */
#define MAX_OUT_PIXELS    (1024 * 1024)           /* refuse absurd picture sizes (4 MB of RGB565 per buffer) */
#define DECODE_TIMEOUT_MS 200
#define TASK_STACK        6144
#define TASK_PRIO         4                       /* below the audio task (6) so the sound never stutters */
#define MAX_DROP_RUN      4                       /* after this many skipped pictures in a row, show one anyway */
#define MIN_FPS 1
#define MAX_FPS 60
#define LATE_MIN_US       40000                   /* a picture this late (or a frame period, if longer) is skipped */
#define AUDIO_FILL_BYTES  (32 * 1024)             /* audio read per refill step, so one burst never holds a frame */
#define AUDIO_ITEM_MS     50                      /* PCM is queued in pieces of this length */
#define AUDIO_FILE_BUF    4096                    /* stdio buffer of the audio reader (PSRAM) */
#define AUDIO_START_MS    2000                    /* longest wait for the sound to start before the first picture */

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
static int busy_token = -1;                /* storage_mark_open() token: FTP must not delete the open clip */
static container_t fmt;
static uint32_t frame_us;               /* frame period in microseconds (MP4: the average) */
static uint32_t cur_us;                 /* how long the picture just read stays on screen */
static int64_t cur_pts;                 /* presentation time of the picture just read (us from the start) */
static uint64_t frame_no;               /* pictures read so far (raw MJPEG, AVI) */
static char err_text[200];              /* video_error_text(); written by video_open() only */
static char note_text[100];             /* video_note_text(); written by video_open() only */

static uint8_t *in_buf;                 /* one compressed picture, DMA-readable */
static size_t in_cap;

static uint8_t *sbuf;                   /* raw MJPEG: scan window over the file */
static size_t s_len, s_pos;             /* bytes in the window / scan position */
static bool s_eof;

static avi_info_t avi;                  /* AVI: header (streams, time bases, 'movi' range) */
static long movi_end;                   /* AVI: file offset where the current 'movi' list (the frames) ends */
static uint64_t riff_end;               /* AVI: end of the RIFF list holding it (an OpenDML 'AVIX' may follow) */
static uint64_t avi_size;               /* AVI: file length */

static mp4_file_t mp4;                  /* MP4: tracks found in 'moov' (mp4.io reads through fp) */
static mp4_iter_t mp4_it;               /* MP4: video sample iterator; its table windows are in PSRAM */

static uint8_t *out_buf[2];             /* decoded pictures (RGB565), DMA-writable */
static size_t out_cap;                  /* allocated size of each */
static video_frame_t out_info[2];       /* size/stride of the picture in each buffer */

/* ---- sound track producer (player task) ---- */
static bool has_audio;                  /* a sound track is open in av_audio (ar is then valid) */
static FILE *afp;                       /* second handle on the file: the audio reader's own position */
static uint8_t *afp_buf;                /* its stdio buffer (PSRAM) */
/* The audio reader's state, in PSRAM for the playback (internal RAM is the scarce resource) */
typedef struct {
    av_audio_format_t fmt;
    avi_io_t avi_io;                    /* AVI: chunk walker over afp */
    avi_iter_t avi_it;
    uint64_t chunks, bytes;             /* AVI: audio chunks / bytes before the next one (for its time) */
    mp4_io_t mp4_io;                    /* MP4: sample iterator over afp */
    mp4_iter_t mp4_it;
    struct {
        bool have;
        uint64_t off;
        uint32_t size;
        int64_t pts;                    /* us */
    } pkt;                              /* the audio packet being queued (PCM may go in several pieces) */
    uint32_t item_max;                  /* bytes queued per ring item (PCM: AUDIO_ITEM_MS, frame-aligned) */
    uint32_t frame_bytes;               /* PCM bytes per frame (all channels); 0 for compressed */
    bool eof, filling, primed;
} audio_reader_t;
static audio_reader_t *ar;
static int64_t wall_base;               /* without the audio clock: media time = esp_timer - wall_base */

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

const char *video_note_text(void)
{
    return note_text[0] ? note_text : NULL;
}

static void set_state(video_state_t s)
{
    portENTER_CRITICAL(&lock);
    state = s;
    portEXIT_CRITICAL(&lock);
    power_activity(POWER_ACT_VIDEO, s != VIDEO_IDLE);   /* full CPU speed, no light sleep while a clip is open */
}

/* Frees everything allocated for one playback (the decoder engine itself is kept for the next one). The
 * player task must have stopped: it is the sound ring's producer. */
static void free_buffers(void)
{
    av_audio_close();
    has_audio = false;
    if (ar) mp4_iter_free(&ar->mp4_it);
    heap_caps_free(ar);
    ar = NULL;
    if (afp) fclose(afp);
    afp = NULL;
    heap_caps_free(afp_buf);
    afp_buf = NULL;
    mp4_iter_free(&mp4_it);
    if (fp) fclose(fp);
    fp = NULL;
    storage_mark_close(busy_token);
    busy_token = -1;
    free(in_buf);
    free(sbuf);
    free(out_buf[0]);
    free(out_buf[1]);
    in_buf = sbuf = out_buf[0] = out_buf[1] = NULL;
    in_cap = out_cap = 0;
    memset(out_info, 0, sizeof(out_info));
}

/* File read callback shared by the MP4 and AVI parsers: reads through ctx (the audio reader's handle) or, when
 * ctx is NULL, through fp. Offsets are 64-bit in the file formats; if this C library's off_t is only 32-bit,
 * data beyond 2 GB cannot be reached: the read fails (playback stops with an error) instead of the offset
 * wrapping around to the wrong place. */
static int file_read_at(void *ctx, uint64_t off, void *buf, size_t len)
{
    FILE *f = ctx ? ctx : fp;
    if (sizeof(off_t) < 8 && off + len > (uint64_t)INT32_MAX) return -1;
    if (fseeko(f, (off_t)off, SEEK_SET)) return -1;
    return fread(buf, 1, len, f) == len ? 0 : -1;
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

/* Parses the header (avi.c): frame period, streams, the 'movi' range. Pictures are then read in file order
 * from the start of 'movi' through fp; the audio stream has its own reader (audio_setup_avi). */
static esp_err_t avi_open(void)
{
    struct stat st;
    if (fstat(fileno(fp), &st) != 0) return ESP_ERR_INVALID_SIZE;
    /* This C library's off_t (and the long offsets used below) are 32-bit: files of 2-4 GB show a negative
     * size and cannot be read past 2 GB. OpenDML files up to 2 GB play through all their 'AVIX' parts. */
    if (st.st_size < 0 || (sizeof(off_t) < 8 && (uint64_t)st.st_size > INT32_MAX)) {
        snprintf(err_text, sizeof(err_text), "Video files over 2 GB can't be played.\nSplit or re-encode it:\n"
                 VIDEO_CONVERT_CMD);
        return ESP_ERR_INVALID_SIZE;
    }
    avi_size = (uint64_t)st.st_size;
    avi_io_t io = {.read_at = file_read_at, .ctx = NULL, .size = avi_size};
    avi_err_t e = avi_parse(&avi, &io);
    if (e != AVI_OK) return e == AVI_ERR_IO ? ESP_FAIL : ESP_ERR_INVALID_RESPONSE;
    if (avi.frame_us) frame_us = avi.frame_us;
    movi_end = (long)avi.movi_end;
    riff_end = avi.riff_end;
    return fseek(fp, (long)avi.movi_start, SEEK_SET) == 0 ? ESP_OK : ESP_FAIL;
}

/* At the end of a 'movi' list: moves fp to the start of the next OpenDML 'AVIX' part's 'movi' (avi.c).
 * False when there is none (the clip has ended) or it cannot be read. */
static bool avi_next_part(void)
{
    avi_io_t io = {.read_at = file_read_at, .ctx = NULL, .size = avi_size};
    avi_segment_t seg;
    int r = avi_next_segment(&io, riff_end, &seg);
    if (r < 0) ESP_LOGW(TAG, "cannot read the next AVI part at %" PRIu64, riff_end);
    if (r <= 0) return false;
    ESP_LOGI(TAG, "OpenDML: next part at %" PRIu64 " (%" PRIu64 " MB)", seg.movi_start, seg.movi_start >> 20);
    movi_end = (long)seg.movi_end;
    riff_end = seg.riff_end;
    return fseek(fp, (long)seg.movi_start, SEEK_SET) == 0;
}

/* Reads the next video chunk ('##dc', a compressed picture) of the current 'movi' list into in_buf, skipping
 * audio and other chunks. Returns 1 with *len set (0 = empty chunk, meaning "repeat the previous picture"),
 * 0 at the end of the list, -1 on error. Sets cur_pts from the video stream's time base (more exact than the
 * rounded avih frame period). */
static int avi_next_in_movi(size_t *len)
{
    uint8_t c[8];
    while (ftell(fp) + 8 <= movi_end) {
        if (fread(c, 1, 8, fp) != 8) return 0;
        uint32_t size = le32(c + 4);
        if (is_fourcc(c, "LIST")) {          /* 'rec ' groups: step inside by skipping just the list type */
            fseek(fp, 4, SEEK_CUR);
            continue;
        }
        if (c[2] == 'd' && (c[3] == 'c' || c[3] == 'b')) {
            const avi_stream_t *v = &avi.video;
            cur_pts = v->scale && v->rate ? (int64_t)(frame_no * v->scale * 1000000 / v->rate)
                                          : (int64_t)(frame_no * frame_us);
            frame_no++;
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
            fseek(fp, size + (size & 1), SEEK_CUR);
            *len = 0;                        /* keeps the timing: the previous picture stays */
            return 1;
        }
        fseek(fp, size + (size & 1), SEEK_CUR);
    }
    return 0;
}

/* Next picture of the clip: avi_next_in_movi(), going on into the next OpenDML part at the end of each 'movi'
 * list. Same return values; 0 only at the end of the last part. */
static int avi_next(size_t *len)
{
    for (;;) {
        int r = avi_next_in_movi(len);
        if (r != 0) return r;
        if (!avi_next_part()) return 0;
    }
}

/* ------------------------------------------------------------------ MP4 / MOV reader */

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
 * is the track's average; pacing uses each sample's own time (mp4_next sets cur_pts and cur_us). */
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
    mp4_io_t io = {.read_at = file_read_at, .ctx = NULL, .size = (uint64_t)st.st_size};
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
    cur_pts = mp4_time_us(&mp4, &mp4.video, s.dts);
    *len = 0;
    if (s.size == 0) return 1;
    if (s.size > in_cap) {
        ESP_LOGW(TAG, "picture of %" PRIu32 " bytes is too large, skipped", s.size);
        return 1;
    }
    if (file_read_at(NULL, s.offset, in_buf, s.size)) return -1;
    *len = s.size;
    return 1;
}

/* ------------------------------------------------------------------ sound track: setup */

/* Sets note_text to say the video plays without sound, and why */
static void no_sound(const char *why)
{
    snprintf(note_text, sizeof(note_text), "Playing without sound:\n%s", why);
    ESP_LOGW(TAG, "no sound: %s", why);
}

/* Opens the second file handle the audio reader uses, with a PSRAM stdio buffer (a default one would come
 * from internal RAM, which is scarce with Bluetooth on) */
static bool open_audio_file(const char *path)
{
    afp = fopen(path, "rb");
    if (!afp) return false;
    afp_buf = heap_caps_malloc(AUDIO_FILE_BUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (afp_buf) setvbuf(afp, (char *)afp_buf, _IOFBF, AUDIO_FILE_BUF);
    return true;
}

/* AVI: maps the WAVEFORMATEX to a sound track format. False (with note_text set) if it cannot be played. */
static bool audio_format_avi(void)
{
    if (!avi.audio.present) {
        no_sound("the file has no sound track");
        return false;
    }
    ar->fmt.sample_rate = avi.sample_rate;
    ar->fmt.channels = avi.channels;
    ar->fmt.bits = avi.bits;
    ar->fmt.byte_rate = avi.avg_bytes;
    ar->fmt.start_us = avi_audio_time_us(&avi, 0, 0);
    switch (avi.format_tag) {
    case AVI_WAVE_PCM:
        ar->fmt.codec = AV_CODEC_PCM;   /* little-endian; 8-bit is unsigned as in WAV */
        break;
    case AVI_WAVE_MP3:
        ar->fmt.codec = AV_CODEC_MP3;
        break;
    case AVI_WAVE_AAC:
        ar->fmt.codec = AV_CODEC_AAC;
        ar->fmt.asc_len = avi.extra_len < sizeof(ar->fmt.asc) ? avi.extra_len : sizeof(ar->fmt.asc);
        memcpy(ar->fmt.asc, avi.extra, ar->fmt.asc_len);
        break;
    default: {
        char why[48];
        snprintf(why, sizeof(why), "audio format 0x%04X isn't supported", avi.format_tag);
        no_sound(why);
        return false;
    }
    }
    return true;
}

/* MP4: maps the audio track to a sound track format. False (with note_text set) if it cannot be played. */
static bool audio_format_mp4(void)
{
    const mp4_track_t *a = &mp4.audio;
    if (!a->present) {
        no_sound("the file has no sound track");
        return false;
    }
    ar->fmt.sample_rate = a->sample_rate;
    ar->fmt.channels = a->channels;
    ar->fmt.bits = a->bits;
    ar->fmt.start_us = mp4_time_us(&mp4, a, 0);   /* negative by the AAC priming the edit list skips */
    ar->fmt.byte_rate = 40000;                    /* compressed: up to 320 kbit/s */
    switch (a->codec) {
    case MP4_CODEC_PCM:
        ar->fmt.codec = AV_CODEC_PCM;
        ar->fmt.big_endian = a->big_endian && a->bits > 8;
        ar->fmt.signed8 = a->bits == 8 && strcmp(a->fourcc, "raw ") != 0;   /* only 'raw ' is unsigned */
        ar->fmt.byte_rate = a->sample_rate * a->channels * (a->bits / 8);
        break;
    case MP4_CODEC_AAC:
        ar->fmt.codec = AV_CODEC_AAC;
        ar->fmt.asc_len = a->dsi_len < sizeof(ar->fmt.asc) ? a->dsi_len : sizeof(ar->fmt.asc);
        memcpy(ar->fmt.asc, a->dsi, ar->fmt.asc_len);
        break;
    case MP4_CODEC_MP3:
        ar->fmt.codec = AV_CODEC_MP3;
        break;
    default: {
        char why[48];
        snprintf(why, sizeof(why), "%s audio isn't supported", a->codec_name ? a->codec_name : "this");
        no_sound(why);
        return false;
    }
    }
    if (a->codec == MP4_CODEC_PCM && a->sample_size && a->sample_size != a->channels * (a->bits / 8)) {
        /* Old QuickTime files may count PCM in other units; the sample sizes would not match the frames */
        no_sound("this PCM layout isn't supported");
        return false;
    }
    return true;
}

/* Prepares the sound track of the open file: format, audio reader, av_audio session. Any failure only
 * means the video plays silently (note_text says why). */
static void audio_setup(const char *path)
{
    has_audio = false;
    if (fmt == FMT_MJPEG) return;   /* raw MJPEG has no sound; nothing to say about it */
    ar = heap_caps_calloc(1, sizeof(*ar), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);   /* zeroed: nothing queued */
    if (!ar) {
        no_sound("out of memory");
        return;
    }
    ar->filling = true;

    bool ok = fmt == FMT_AVI ? audio_format_avi() : audio_format_mp4();
    if (!ok) return;
    if (!open_audio_file(path)) {
        no_sound("cannot open the file twice");
        return;
    }
    struct stat st;
    uint64_t size = fstat(fileno(afp), &st) == 0 && st.st_size > 0 ? (uint64_t)st.st_size : 0;
    if (fmt == FMT_AVI) {
        ar->avi_io = (avi_io_t){.read_at = file_read_at, .ctx = afp, .size = size};
        avi_iter_init(&ar->avi_it, &avi, &ar->avi_io, avi.audio.stream, "wb");
    } else {
        ar->mp4_io = (mp4_io_t){.read_at = file_read_at, .ctx = afp, .size = size};
        if (mp4_iter_init(&ar->mp4_it, &ar->mp4_io, &mp4.audio) != MP4_OK) {
            no_sound("out of memory");
            return;
        }
    }

    /* PCM goes in AUDIO_ITEM_MS pieces (whole frames); compressed packets go one per item */
    ar->frame_bytes = ar->fmt.codec == AV_CODEC_PCM ? ar->fmt.channels * (ar->fmt.bits / 8) : 0;
    ar->item_max = AV_AUDIO_ITEM_MAX;
    if (ar->frame_bytes) {
        uint32_t want = ar->fmt.sample_rate * AUDIO_ITEM_MS / 1000 * ar->frame_bytes;
        if (want && want < ar->item_max) ar->item_max = want;
        ar->item_max -= ar->item_max % ar->frame_bytes;
        if (!ar->item_max) ar->item_max = ar->frame_bytes;
    }

    esp_err_t err = av_audio_open(&ar->fmt);
    if (err != ESP_OK) {
        no_sound(err == ESP_ERR_NOT_SUPPORTED ? "this audio format isn't supported" : "audio unavailable");
        return;
    }
    has_audio = true;
    ESP_LOGI(TAG, "sound: codec %d, %" PRIu32 " Hz, %u ch, starts at %" PRId64 " us", ar->fmt.codec,
             ar->fmt.sample_rate, ar->fmt.channels, ar->fmt.start_us);
}

/* ------------------------------------------------------------------ sound track: reading ahead */

/* Fetches the next audio packet (location, size, time) into ar->pkt. 1 ok, 0 end, -1 read error. */
static int audio_fetch(void)
{
    if (fmt == FMT_AVI) {
        avi_chunk_t c;
        int r = avi_iter_next(&ar->avi_it, &c);
        if (r <= 0) return r;
        ar->pkt.off = c.offset;
        ar->pkt.size = c.size;
        ar->pkt.pts = avi_audio_time_us(&avi, ar->chunks, ar->bytes);
        ar->chunks++;
        ar->bytes += c.size;
        return 1;
    }
    mp4_sample_t s;
    int r = mp4_iter_next_run(&ar->mp4_it, &s, ar->item_max);
    if (r <= 0) return r;
    ar->pkt.off = s.offset;
    ar->pkt.size = s.size;
    ar->pkt.pts = mp4_time_us(&mp4, &mp4.audio, s.dts);
    return 1;
}

static void audio_mark_primed(void)
{
    if (!ar->primed) av_audio_primed();
    ar->primed = true;
}

/* Tops up the sound ring. Called often by the player task (between pictures and while waiting); does nothing
 * until less than half of AV_AUDIO_AHEAD_MS is queued, then reads up to AV_AUDIO_AHEAD_MS ahead of the clock
 * in steps of at most AUDIO_FILL_BYTES per call. Never waits: a full ring just ends the step. */
static void audio_fill(void)
{
    if (!has_audio || ar->eof) return;
    if (av_audio_done()) {      /* the sound stopped (error, alarm): stop reading for it */
        ar->eof = true;
        return;
    }
    int64_t clock;
    if (!av_audio_clock_us(&clock)) clock = ar->fmt.start_us;   /* not started yet: measure from the start */
    const int64_t ahead = AV_AUDIO_AHEAD_MS * 1000LL;
    if (!ar->filling) {
        if (ar->pkt.have && ar->pkt.pts - clock >= ahead / 2) return;
        ar->filling = true;
    }
    for (size_t budget = AUDIO_FILL_BYTES; budget;) {
        if (!ar->pkt.have) {
            int r = audio_fetch();
            if (r <= 0) {
                if (r < 0) ESP_LOGW(TAG, "audio read error, sound ends here");
                ar->eof = true;
                av_audio_eof();
                return;
            }
            ar->pkt.have = true;
        }
        if (ar->pkt.pts - clock >= ahead) {
            ar->filling = false;
            audio_mark_primed();
            return;
        }
        size_t len = ar->pkt.size;
        if (ar->frame_bytes) {
            if (len > ar->item_max) len = ar->item_max;
        } else if (len > AV_AUDIO_ITEM_MAX) {
            ESP_LOGW(TAG, "audio packet of %" PRIu32 " bytes skipped", ar->pkt.size);
            ar->pkt.have = false;
            continue;
        }
        if (len == 0) {
            ar->pkt.have = false;
            continue;
        }
        uint8_t *p = av_audio_push_begin(len);
        if (!p) {               /* ring full: enough queued */
            ar->filling = false;
            audio_mark_primed();
            return;
        }
        if (file_read_at(afp, ar->pkt.off, p, len)) {
            /* The reserved item cannot be taken back: queue silence (PCM) or a frame the decoder drops */
            memset(p, 0, len);
            av_audio_push_end(p);
            ESP_LOGW(TAG, "audio read error, sound ends here");
            ar->eof = true;
            av_audio_eof();
            return;
        }
        av_audio_push_end(p);
        budget -= len < budget ? len : budget;
        ar->pkt.off += len;
        ar->pkt.size -= len;
        if (ar->frame_bytes && ar->fmt.sample_rate) {
            ar->pkt.pts += (int64_t)(len / ar->frame_bytes) * 1000000 / ar->fmt.sample_rate;
        }
        if (ar->pkt.size == 0) ar->pkt.have = false;
    }
}

/* ------------------------------------------------------------------ media clock */

/* Media time now (us from the start of the file): the audio clock when it runs (then the wall clock is
 * re-based on it, so a later fall-back continues from there), else the wall clock. */
static int64_t media_now(bool *from_audio)
{
    int64_t now = esp_timer_get_time(), a;
    if (has_audio && av_audio_clock_us(&a)) {
        wall_base = now - a;
        if (from_audio) *from_audio = true;
        return a;
    }
    if (from_audio) *from_audio = false;
    return now - wall_base;
}

/* Blocks while paused (sound paused too). The wall clock is shifted by the pause length; the audio clock was
 * frozen by av_audio. Returns false if a stop was requested. */
static bool hold_while_paused(void)
{
    if (state != VIDEO_PAUSED) return !stop_req;
    int64_t since = esp_timer_get_time();
    while (state == VIDEO_PAUSED && !stop_req) vTaskDelay(pdMS_TO_TICKS(20));
    wall_base += esp_timer_get_time() - since;
    return !stop_req;
}

/* Before the first picture: lets the sound start, so the picture does not run ahead and then freeze while
 * the output fills. Gives up after AUDIO_START_MS (the video then runs from the wall clock). */
static void wait_audio_start(void)
{
    if (!has_audio) return;
    int64_t until = esp_timer_get_time() + AUDIO_START_MS * 1000LL, t;
    while (!stop_req && esp_timer_get_time() < until && !av_audio_done() && !av_audio_clock_us(&t)) {
        audio_fill();
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (!av_audio_clock_us(&t)) ESP_LOGW(TAG, "sound did not start, video runs on its own clock");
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
 * index, or -1 if a stop was requested meanwhile. Keeps the sound fed while waiting. */
static int wait_free_buffer(void)
{
    for (;;) {
        if (stop_req) return -1;
        portENTER_CRITICAL(&lock);
        int idx = -1;
        if (pending < 0) idx = shown == 0 ? 1 : 0;
        portEXIT_CRITICAL(&lock);
        if (idx >= 0) return idx;
        audio_fill();
        vTaskDelay(pdMS_TO_TICKS(2));
    }
}

/* Holds the decoded picture until the media clock reaches pts, feeding the sound meanwhile. False on stop. */
static bool wait_until(int64_t pts)
{
    for (;;) {
        if (!hold_while_paused()) return false;
        int64_t early = pts - media_now(NULL);
        if (early <= 1000) return true;
        audio_fill();
        int64_t ms = early / 1000;
        vTaskDelay(pdMS_TO_TICKS(ms > 10 ? 10 : ms));   /* short steps: pause, stop and refills stay prompt */
    }
}

static void player_task(void *arg)
{
    unsigned shown_frames = 0, dropped = 0, drop_run = 0;
    bool first = true;

    /* Prefill the sound ring (about AV_AUDIO_AHEAD_MS) before anything is shown */
    while (has_audio && !ar->primed && !ar->eof && !stop_req) audio_fill();

    while (!stop_req) {
        if (!hold_while_paused()) break;

        size_t len = 0;
        cur_us = frame_us;                   /* MP4 samples carry their own duration: mp4_next() sets it */
        int r;
        if (fmt == FMT_AVI) {
            r = avi_next(&len);
        } else if (fmt == FMT_MP4) {
            r = mp4_next(&len);
        } else {
            cur_pts = (int64_t)(frame_no++ * frame_us);
            r = mjpeg_next(&len);
        }
        if (r <= 0) {
            set_state(r == 0 ? VIDEO_ENDED : VIDEO_ERROR);
            break;
        }
        audio_fill();
        if (len == 0) continue;              /* "repeat the previous picture": it simply stays */

        /* Behind the clock by more than a frame (slow SD read, big picture, or the sound ran ahead): skip
         * decoding this one to catch up. If even reading cannot keep up, skipping would never end, so after a
         * few skips one picture is shown anyway; on the wall clock the schedule then restarts from it. */
        bool audio_clock;
        int64_t late = cur_us > LATE_MIN_US ? cur_us : LATE_MIN_US;
        if (!first && media_now(&audio_clock) > cur_pts + late) {
            if (++drop_run < MAX_DROP_RUN) {
                dropped++;
                continue;
            }
            if (!audio_clock) wall_base = esp_timer_get_time() - cur_pts;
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
            continue;
        }

        if (first) {
            /* Start the clocks: the sound, or the wall clock from this picture's time */
            wait_audio_start();
            wall_base = esp_timer_get_time() - cur_pts;
            first = false;
        }
        if (!wait_until(cur_pts)) break;
        portENTER_CRITICAL(&lock);
        pending = dst;
        portEXIT_CRITICAL(&lock);
        shown_frames++;
    }
    /* No more packets will come: the sound plays out what is queued, then ends */
    if (has_audio && !ar->eof) av_audio_eof();
    ESP_LOGI(TAG, "stopped: %u frames shown, %u dropped", shown_frames, dropped);
    xSemaphoreGive(exited);
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ public API */

esp_err_t video_open(const char *path)
{
    video_close();
    err_text[0] = 0;
    note_text[0] = 0;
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
    busy_token = storage_mark_open(path);   /* -1 (table full) is harmless: FatFs's FS_LOCK still protects it */
    setvbuf(fp, NULL, _IOFBF, 16 * 1024);    /* fewer, larger SD transfers for the small header reads */

    fmt = has_ext(path, "avi") ? FMT_AVI : has_ext(path, "mjpeg") || has_ext(path, "mjpg") ? FMT_MJPEG : FMT_MP4;
    frame_us = 1000000 / VIDEO_DEFAULT_FPS;
    frame_no = 0;
    cur_pts = 0;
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
    audio_setup(path);                       /* failures only mean no sound */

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
    free_buffers();                              /* also ends the sound track */
    portENTER_CRITICAL(&lock);
    shown = pending = -1;
    portEXIT_CRITICAL(&lock);
    set_state(VIDEO_IDLE);
}

void video_pause(bool pause)
{
    bool changed = false;
    portENTER_CRITICAL(&lock);
    if (pause && state == VIDEO_PLAYING) {
        state = VIDEO_PAUSED;
        changed = true;
    } else if (!pause && state == VIDEO_PAUSED) {
        state = VIDEO_PLAYING;
        changed = true;
    }
    portEXIT_CRITICAL(&lock);
    if (changed && has_audio) av_audio_pause(pause);   /* the sound (and so the clock) stops with the picture */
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
