/*
 * Audio engine: plays files from the SD card through the PCM5100A I2S DAC.
 *
 * Structure:
 *  - The UI calls the public functions below (audio_play, audio_next, ...). They never block: each one
 *    only posts a request to the `requests` queue (or flips an atomic flag, for pause and volume).
 *  - A single audio task, pinned to core 1, owns the decoder, the I2S channel and the play queue.
 *    It reads requests, decodes the file in chunks and writes 16-bit stereo PCM to the DAC.
 *  - A pending request means "stop what you are doing": the decode loop checks the queue between
 *    chunks (interrupted()) and returns early, so a tap on Stop/Next takes effect within one chunk.
 *
 * Decoding uses Espressif's esp_audio_codec "simple decoder", which accepts arbitrary-sized chunks of
 * a file, finds the frames itself (container parsing) and returns PCM. The decoder is chosen from the
 * file extension (see `formats`).
 *
 * Play queue: starting a track queues every playable file of its folder, in the same order as the
 * Library list (folders first, then names ignoring case). When a track ends the next one starts
 * automatically; at the end of the folder playback stops.
 *
 * Internet radio: audio_play_stream() plays a URL instead of a file. The download runs in stream.c's own
 * task into a PSRAM ring buffer; this task reads from that buffer (source_read), waiting for STREAM_PREBUFFER
 * bytes first, and picks the decoder from the stream's Content-Type. Streams have no queue.
 *
 * Bluetooth speaker: audio_play_bt() plays the PCM a phone sends over A2DP (bt.c decodes it into a ring
 * buffer). It goes through the same I2S/volume path; it ends when the phone stops sending or another request
 * arrives. The audio clocks of phone and DAC drift slightly apart, so play_bt() keeps the buffer level in
 * a band (see BT_*): it refills before (re)starting and drops a little audio when the buffer runs too full.
 *
 * Alarm: audio_alarm() (used by the countdown timer) stops the music and plays a generated beep
 * pattern instead, until the next request (normally audio_stop()) or ALARM_MAX_S.
 */
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_aac_dec.h"
#include "esp_adpcm_dec.h"
#include "esp_alac_dec.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"   /* declares the WAV/M4A/OGG container registrations */
#include "esp_flac_dec.h"
#include "esp_g711_dec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mp3_dec.h"
#include "esp_opus_dec.h"
#include "esp_pcm_dec.h"
#include "esp_vorbis_dec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "audio.h"
#include "audio_art.h"
#include "bt.h"
#include "library.h"
#include "pcm.h"
#include "pins.h"
#include "power.h"
#include "stream.h"

#define READ_BYTES     (32 * 1024)  /* file bytes read from the SD card per chunk */
#define DECODE_BYTES   (16 * 1024)  /* initial decoder output buffer; grown on demand (e.g. 24-bit FLAC blocks) */
#define DMA_COUNT      6            /* I2S DMA descriptors ... */
#define DMA_FRAMES     240          /* ... of this many stereo frames each (~33 ms of buffering at 44.1 kHz) */
#define MAX_QUEUE      256          /* folder entries read when building the play queue */
#define RESTART_AFTER  3            /* seconds after which "previous" restarts the track instead */
#define PATH_BYTES     352          /* full path: folder (up to 256) + "/" + file name (up to 95), or a stream URL */

/* Alarm sound: ALARM_BEEPS beeps of ALARM_HZ, ALARM_BEEP_MS long and ALARM_STEP_MS apart, repeated every
 * ALARM_CYCLE_MS. A 22.05 kHz output rate is plenty for a 1.76 kHz tone. */
#define ALARM_RATE     22050
#define ALARM_HZ       1760.0f
#define ALARM_BEEPS    3
#define ALARM_BEEP_MS  150
#define ALARM_STEP_MS  250
#define ALARM_CYCLE_MS 1500
#define ALARM_RAMP_MS  5            /* fade in/out per beep, so the tone starts and ends without a click */
#define ALARM_MAX_S    60           /* safety stop if nobody calls audio_stop() */

/* Bluetooth input: playback starts once BT_PREBUFFER_MS of audio is buffered (and restarts that way after
 * running dry). Above BT_HIGH_PERCENT of the buffer the phone is sending faster than the DAC plays, and
 * BT_TRIM_MS of audio is dropped to bring the delay back down. */
#define BT_PREBUFFER_MS 120
#define BT_HIGH_PERCENT 75
#define BT_TRIM_MS      20
#define BT_CHUNK        4096         /* PCM bytes moved per write (~23 ms at 44.1 kHz stereo) */

/* What a request asks the audio task to do */
typedef enum {
    REQ_STOP,       /* stop playback, keep the current track for a later replay */
    REQ_PLAY,       /* play `path` and queue the rest of its folder */
    REQ_NEXT,       /* skip to the next queued track */
    REQ_PREVIOUS,   /* restart the track, or go to the previous one in its first seconds */
    REQ_ALARM,      /* stop the music and beep until the next request */
    REQ_STREAM,     /* play the internet radio stream at `path` (a URL); no queue */
    REQ_BT,         /* play the audio a phone sends over Bluetooth, until it stops */
} request_type_t;

typedef struct {
    request_type_t type;
    unsigned id;              /* REQ_PLAY/REQ_STREAM: track id already handed out to the UI */
    char path[PATH_BYTES];    /* REQ_PLAY: file path; REQ_STREAM: URL */
} request_t;

/* File extension -> simple-decoder type. The containers pick the codec inside on their own:
 * WAV holds PCM/ADPCM/G.711, M4A holds AAC/ALAC/MP3, OGG holds Vorbis/Opus. */
static const struct {
    const char *ext;
    esp_audio_simple_dec_type_t type;
} formats[] = {
    {"mp3", ESP_AUDIO_SIMPLE_DEC_TYPE_MP3}, {"aac", ESP_AUDIO_SIMPLE_DEC_TYPE_AAC},
    {"m4a", ESP_AUDIO_SIMPLE_DEC_TYPE_M4A}, {"flac", ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC},
    {"wav", ESP_AUDIO_SIMPLE_DEC_TYPE_WAV}, {"ogg", ESP_AUDIO_SIMPLE_DEC_TYPE_OGG},
    {"oga", ESP_AUDIO_SIMPLE_DEC_TYPE_OGG}, {"opus", ESP_AUDIO_SIMPLE_DEC_TYPE_OGG},
};

static const char *TAG = "audio";

/* UI -> audio task. Holding a message also means "interrupt the current track". */
static QueueHandle_t requests;

/* Shared state, written by one side and read by the other; atomics so no lock is needed */
static atomic_int state;                  /* audio_state_t, written by the audio task */

/* Every state change goes through here so the power manager knows when the I2S stream is live:
 * while a track is loading, playing or paused (the task keeps feeding silence) light sleep is blocked. */
static void set_state(audio_state_t s)
{
    atomic_store(&state, s);
    power_activity(POWER_ACT_AUDIO, s == AUDIO_PLAYING || s == AUDIO_LOADING || s == AUDIO_PAUSED);
}
static atomic_int volume = 15;            /* 0..100 %, low default to protect headphone listeners */
static atomic_bool paused;                /* set by the UI, honoured by the decode loop */
static atomic_uint elapsed;               /* seconds played of the current track */
static atomic_uint serial;                /* last track id handed out; ids start at 1 */
static atomic_int queue_index, queue_count;
/* What the current (or last) track comes from; decides which screen shows it */
typedef enum { SRC_FILE, SRC_STREAM, SRC_BT } source_kind_t;
static atomic_int source_kind;            /* source_kind_t */

/* Current track (path + id) shown by the UI. Written by both the UI (audio_play) and the audio task
 * (auto-advance, next/previous), so it is guarded by a mutex. */
static SemaphoreHandle_t track_lock;
static char track_path[PATH_BYTES];
static unsigned track_id;

/* Play queue: the folder and its playable file names. Only the audio task touches these. */
static char queue_folder[PATH_BYTES];
static lib_entry_t *queue;

/* Decoder type for a file name, from its extension; NONE if the format is not playable */
static esp_audio_simple_dec_type_t decoder_type(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (!ext) return ESP_AUDIO_SIMPLE_DEC_TYPE_NONE;
    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); i++)
        if (!strcasecmp(ext + 1, formats[i].ext)) return formats[i].type;
    return ESP_AUDIO_SIMPLE_DEC_TYPE_NONE;
}

bool audio_is_supported(const char *name)
{
    return decoder_type(name) != ESP_AUDIO_SIMPLE_DEC_TYPE_NONE;
}

/* Publishes the track that is about to play, for audio_track() */
static void set_track(const char *path, unsigned id)
{
    xSemaphoreTake(track_lock, portMAX_DELAY);
    strlcpy(track_path, path, sizeof(track_path));
    track_id = id;
    xSemaphoreGive(track_lock);
}

unsigned audio_track(char *path, size_t size)
{
    if (!track_lock) return 0;   /* audio_init() failed: there is never a track */
    xSemaphoreTake(track_lock, portMAX_DELAY);
    unsigned id = track_id;
    if (path && size) strlcpy(path, track_path, size);
    xSemaphoreGive(track_lock);
    return id;
}

void audio_queue_position(int *index, int *count)
{
    *index = atomic_load(&queue_index);
    *count = atomic_load(&queue_count);
}

/* Posts a request. Play and stop replace anything still pending (a newer choice makes older skips
 * pointless); next/previous are appended so quick repeated taps skip several tracks. If the queue is
 * full the skip is dropped, which only happens when tapping much faster than tracks can open. */
static void send(request_t *request, bool replace)
{
    if (replace) {
        xQueueReset(requests);
        xQueueSend(requests, request, 0);
    } else if (xQueueSend(requests, request, 0) != pdTRUE) {
        ESP_LOGD(TAG, "Request dropped");
    }
}

esp_err_t audio_play(const char *path)
{
    if (!requests) return ESP_ERR_INVALID_STATE;
    request_t request = {.type = REQ_PLAY};
    size_t len = strlen(path);
    /* The path must be absolute-ish (contain a folder) so the queue can be built from that folder */
    if (len >= sizeof(request.path) || !audio_is_supported(path) || !strrchr(path, '/')) return ESP_ERR_INVALID_ARG;
    memcpy(request.path, path, len + 1);
    request.id = atomic_fetch_add(&serial, 1) + 1;
    atomic_store(&paused, false);
    atomic_store(&source_kind, SRC_FILE);
    /* Publish the track right away so the Now Playing screen shows the new title immediately,
     * not only once the audio task has picked the request up */
    set_track(path, request.id);
    send(&request, true);
    return ESP_OK;
}

esp_err_t audio_play_stream(const char *url)
{
    if (!requests) return ESP_ERR_INVALID_STATE;
    request_t request = {.type = REQ_STREAM};
    size_t len = strlen(url);
    if (len >= sizeof(request.path) || (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)))
        return ESP_ERR_INVALID_ARG;
    memcpy(request.path, url, len + 1);
    request.id = atomic_fetch_add(&serial, 1) + 1;
    atomic_store(&paused, false);
    atomic_store(&source_kind, SRC_STREAM);
    set_track(url, request.id);
    send(&request, true);
    return ESP_OK;
}

bool audio_is_stream(void)
{
    return atomic_load(&source_kind) == SRC_STREAM;
}

esp_err_t audio_play_bt(void)
{
    if (!requests) return ESP_ERR_INVALID_STATE;
    request_t request = {.type = REQ_BT};
    strlcpy(request.path, "Bluetooth", sizeof(request.path));
    request.id = atomic_fetch_add(&serial, 1) + 1;
    atomic_store(&paused, false);
    atomic_store(&source_kind, SRC_BT);
    set_track(request.path, request.id);
    send(&request, true);
    return ESP_OK;
}

bool audio_is_bt(void)
{
    return atomic_load(&source_kind) == SRC_BT;
}

void audio_stop(void)
{
    if (!requests) return;
    request_t request = {.type = REQ_STOP};
    send(&request, true);
}

void audio_next(void)
{
    int index, count;
    audio_queue_position(&index, &count);
    /* Checked here rather than in the task: any queued request interrupts the playing track,
     * so a "next" on the last track must not be sent at all */
    if (!requests || index + 1 >= count) return;
    request_t request = {.type = REQ_NEXT};
    atomic_store(&paused, false);
    send(&request, false);
}

void audio_previous(void)
{
    if (!requests || !atomic_load(&queue_count)) return;
    request_t request = {.type = REQ_PREVIOUS};
    atomic_store(&paused, false);
    send(&request, false);
}

void audio_alarm(void)
{
    if (!requests) return;
    request_t request = {.type = REQ_ALARM};
    atomic_store(&paused, false);
    send(&request, true);
}

void audio_pause(bool pause)
{
    atomic_store(&paused, pause);
}

audio_state_t audio_state(void)
{
    return atomic_load(&state);
}

unsigned audio_elapsed_seconds(void)
{
    return atomic_load(&elapsed);
}

int audio_volume(void)
{
    return atomic_load(&volume);
}

/* Each knob detent changes the volume by 5 %; a burst is capped at 20 detents */
int audio_adjust_volume(int detents)
{
    if (detents > 20) detents = 20;
    if (detents < -20) detents = -20;
    int level = audio_volume() + 5 * detents;
    level = level < 0 ? 0 : level > 100 ? 100 : level;
    atomic_store(&volume, level);
    return level;
}

void audio_set_volume(int percent)
{
    atomic_store(&volume, percent < 0 ? 0 : percent > 100 ? 100 : percent);
}

/* True when the UI has posted a request the audio task has not handled yet */
static bool interrupted(void)
{
    return uxQueueMessagesWaiting(requests) != 0;
}

/* Creates the I2S TX channel for one track. The DAC is always fed 16-bit stereo; only the sample
 * rate follows the file. The channel is recreated per track, so a rate change between tracks is free. */
static esp_err_t configure_output(i2s_chan_handle_t *tx, unsigned rate)
{
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_desc_num = DMA_COUNT;
    channel.dma_frame_num = DMA_FRAMES;
    channel.auto_clear_after_cb = true;   /* play silence, not stale samples, if decoding falls behind */
    esp_err_t err = i2s_new_channel(&channel, tx, NULL);
    if (err != ESP_OK) return err;
    const i2s_std_config_t config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,   /* the PCM5100A makes its own clock from BCK */
            .bclk = PIN_I2S_BCK,
            .ws = PIN_I2S_WS,
            .dout = PIN_I2S_DO,
            .din = I2S_GPIO_UNUSED,
        },
    };
    return i2s_channel_init_std_mode(*tx, &config);
}

/* Makes sure *buffer (in PSRAM) holds at least `needed` bytes, reallocating if it is smaller.
 * On failure the old buffer is left as it was (and still owned by the caller). */
static bool grow(void **buffer, size_t *capacity, size_t needed)
{
    if (needed <= *capacity) return true;
    void *bigger = heap_caps_realloc(*buffer, needed, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!bigger) return false;
    *buffer = bigger;
    *capacity = needed;
    return true;
}

/* Blocks while paused (amplifier muted). Returns false if a new request arrived meanwhile,
 * meaning the caller should abandon the track. */
static bool wait_while_paused(void)
{
    if (atomic_load(&paused) && !interrupted()) {
        gpio_set_level(PIN_PA_CTRL, 0);
        set_state(AUDIO_PAUSED);
        do {
            vTaskDelay(pdMS_TO_TICKS(20));
        } while (atomic_load(&paused) && !interrupted());
    }
    return !interrupted();
}

/* Where play_track() gets its compressed bytes from: a file on the SD card, or the radio stream (stream.c),
 * which the download task keeps filling in the background. */
typedef struct {
    FILE *file;        /* file source; NULL for the radio stream */
    bool buffering;    /* stream: (re)filling the buffer before playing on */
} source_t;

/* Reads up to n bytes. Returns the count (0 = nothing more), or -1 on an error or when a new request
 * interrupted the wait. *eos is set once the source has no more data after this chunk. */
static int source_read(source_t *src, uint8_t *buf, size_t n, bool *eos)
{
    *eos = false;
    if (src->file) {
        /* Peeking one byte past a full chunk tells whether this is the last one: some parsers (FLAC)
         * only flush their final frame when told about end of stream. */
        size_t count = fread(buf, 1, n, src->file);
        if (count == n) {
            int next = fgetc(src->file);
            if (next != EOF && ungetc(next, src->file) == EOF) return -1;
        }
        if (ferror(src->file)) return -1;
        *eos = feof(src->file);
        return count;
    }
    /* Stream: never runs out by itself, so eos stays false; it ends on a failure or a new request. Before
     * playing (and after running dry) wait for STREAM_PREBUFFER bytes, so short network hiccups do not stutter. */
    for (;;) {
        if (interrupted()) return -1;
        stream_status_t st = stream_status();
        size_t have = stream_buffered();
        if (st == STREAM_FAILED && !have) return -1;
        if (src->buffering && have < STREAM_PREBUFFER && st != STREAM_FAILED) {
            set_state(AUDIO_LOADING);   /* shown as "Buffering" (the DAC plays silence meanwhile) */
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        src->buffering = false;
        size_t got = stream_read(buf, n, 100);
        if (got) return got;
        ESP_LOGW(TAG, "Stream buffer ran dry, rebuffering");
        src->buffering = true;
    }
}

/* Plays one file from start to end, or a radio stream (stream = true, path is the URL) until it fails or
 * is interrupted. Returns true if it played to the end, false on an error or when
 * a new request interrupted it (the caller tells the two apart with interrupted()). */
static bool play_track(const char *path, unsigned id, bool stream)
{
    source_t src = {.buffering = true};
    esp_audio_simple_dec_cfg_t decoder_cfg = {0};
    esp_aac_dec_cfg_t aac_cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
    if (stream) {
        /* Radio: connect, then wait for the server's answer to learn the format */
        if (stream_start(path) != ESP_OK) return false;
        stream_status_t st;
        while ((st = stream_status()) == STREAM_CONNECTING && !interrupted()) vTaskDelay(pdMS_TO_TICKS(50));
        if (st != STREAM_RUNNING) {
            stream_stop();
            return false;
        }
        static const esp_audio_simple_dec_type_t types[] = {
            [STREAM_FMT_MP3] = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3, [STREAM_FMT_AAC] = ESP_AUDIO_SIMPLE_DEC_TYPE_AAC,
            [STREAM_FMT_OGG] = ESP_AUDIO_SIMPLE_DEC_TYPE_OGG, [STREAM_FMT_FLAC] = ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC,
        };
        decoder_cfg.dec_type = types[stream_format()];
        if (decoder_cfg.dec_type == ESP_AUDIO_SIMPLE_DEC_TYPE_AAC) {
            /* Many stations send HE-AAC ("aacp"); without SBR it would play muffled at half the rate */
            aac_cfg.aac_plus_enable = true;
            decoder_cfg.dec_cfg = &aac_cfg;
            decoder_cfg.cfg_size = sizeof(aac_cfg);
        }
    } else {
        src.file = fopen(path, "rb");
        if (!src.file) {
            ESP_LOGW(TAG, "Cannot open %s", path);
            return false;
        }
        /* Decodes the ID3 cover (if any) for the Now Playing background and leaves the file positioned
         * after the ID3 tag; files without one are rewound to the start */
        audio_art_load(src.file, id);
        decoder_cfg.dec_type = decoder_type(path);
    }

    /* Three buffers, all in PSRAM: raw file bytes, decoder output (in the file's own sample format)
     * and the 16-bit stereo copy sent to I2S. The last two grow when a codec needs more. */
    uint8_t *input = heap_caps_malloc(READ_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t decoded_cap = DECODE_BYTES, stereo_cap = 0;
    void *decoded = heap_caps_malloc(decoded_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    void *stereo = NULL;
    esp_audio_simple_dec_handle_t decoder = NULL;
    i2s_chan_handle_t tx = NULL;
    bool ok = false, enabled = false;     /* enabled: I2S started, which happens on the first decoded frame */
    uint64_t frames_played = 0;
    esp_audio_simple_dec_info_t info = {0};
    if (!input || !decoded || esp_audio_simple_dec_open(&decoder_cfg, &decoder) != ESP_AUDIO_ERR_OK) goto done;

    while (!interrupted()) {
        bool eos;
        int count = source_read(&src, input, READ_BYTES, &eos);
        if (count < 0) goto done;
        esp_audio_simple_dec_raw_t raw = {.buffer = input, .len = count, .eos = eos};

        /* Feed the chunk to the decoder until it is used up; each call returns at most one frame */
        while (raw.len && wait_while_paused()) {
            esp_audio_simple_dec_out_t out = {.buffer = decoded, .len = decoded_cap};
            esp_audio_err_t ret = esp_audio_simple_dec_process(decoder, &raw, &out);
            if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                /* Frame bigger than the output buffer: the decoder says how much it needs; retry */
                if (!grow(&decoded, &decoded_cap, out.needed_size)) goto done;
                continue;
            }
            /* No progress at all (nothing consumed, nothing produced) would loop forever: treat as error */
            if (ret != ESP_AUDIO_ERR_OK || raw.consumed > raw.len || (!raw.consumed && !out.decoded_size)) {
                ESP_LOGW(TAG, "Decode error %d in %s", ret, path);
                goto done;
            }
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
            if (!out.decoded_size) continue;   /* bytes went into the parser's cache, no frame yet */

            if (!enabled) {
                /* First frame: now the sample rate and format are known, so the output can start */
                if (esp_audio_simple_dec_get_info(decoder, &info) != ESP_AUDIO_ERR_OK ||
                    !info.sample_rate || !info.channel || !pcm_supported_bits(info.bits_per_sample)) {
                    ESP_LOGW(TAG, "Unsupported output: %u Hz, %u bit, %u channel(s)", (unsigned)info.sample_rate,
                             info.bits_per_sample, info.channel);
                    goto done;
                }
                esp_err_t err = configure_output(&tx, info.sample_rate);
                if (err == ESP_OK) err = i2s_channel_enable(tx);
                if (err != ESP_OK) {
                    ESP_LOGW(TAG, "I2S start failed: %s", esp_err_to_name(err));
                    goto done;
                }
                enabled = true;
                ESP_LOGI(TAG, "Playing %s: %u Hz, %u bit, %u channel(s)", path, (unsigned)info.sample_rate,
                         info.bits_per_sample, info.channel);
            }

            /* Convert the frame to 16-bit stereo with the volume applied. The gain is the volume
             * squared (0..10000), a rough match for how loudness is perceived. */
            size_t frame_bytes = info.channel * (info.bits_per_sample / 8);
            if (out.decoded_size > out.len || out.decoded_size % frame_bytes) goto done;
            size_t frames = out.decoded_size / frame_bytes;
            if (!grow(&stereo, &stereo_cap, frames * 2 * sizeof(int16_t))) goto done;
            int gain = audio_volume() * audio_volume();
            size_t bytes = pcm_to_stereo16(decoded, frames, info.channel, info.bits_per_sample, gain, stereo);
            if (interrupted()) goto done;

            /* Unmute the amplifier only once real audio is about to be written, to avoid pops */
            gpio_set_level(PIN_PA_CTRL, 1);
            set_state(AUDIO_PLAYING);
            if (i2s_channel_write(tx, stereo, bytes, NULL, 200) != ESP_OK) goto done;
            frames_played += frames;
            atomic_store(&elapsed, frames_played / info.sample_rate);
        }
        if (!count || raw.eos) break;   /* whole file fed to the decoder */
    }
    if (enabled && !interrupted()) {
        // Push a full DMA ring of silence so the final samples play before muting.
        size_t bytes = DMA_FRAMES * 2 * sizeof(int16_t);
        if (!grow(&stereo, &stereo_cap, bytes)) goto done;
        memset(stereo, 0, bytes);
        for (int i = 0; i < DMA_COUNT && !interrupted(); i++)
            if (i2s_channel_write(tx, stereo, bytes, NULL, 200) != ESP_OK) goto done;
        ok = true;
    }

done:
    /* Common exit: mute first, then release everything in reverse order of creation */
    gpio_set_level(PIN_PA_CTRL, 0);
    if (enabled) i2s_channel_disable(tx);
    if (tx) i2s_del_channel(tx);
    if (decoder) esp_audio_simple_dec_close(decoder);
    heap_caps_free(stereo);
    heap_caps_free(decoded);
    heap_caps_free(input);
    if (src.file) fclose(src.file);
    else stream_stop();
    return ok;
}

/* Plays the phone's Bluetooth audio (decoded PCM from bt.c) until the phone stops sending and the buffer is
 * empty, or a new request arrives. Returns true if the phone simply stopped, false on an error or when
 * interrupted. A change of the phone's audio format also ends it; the caller then starts over. */
static bool play_bt(void)
{
    static uint8_t in[BT_CHUNK];   /* static: off the task stack */
    unsigned rate = bt_sink_rate(), channels = bt_sink_channels();
    size_t frame_bytes = 2 * channels;
    size_t bytes_per_ms = rate * frame_bytes / 1000;
    int16_t *stereo = heap_caps_malloc(BT_CHUNK / frame_bytes * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    i2s_chan_handle_t tx = NULL;
    bool ok = false, enabled = false, buffering = true;
    uint64_t frames_played = 0;
    int peak = 0;   /* loudest output sample, for the end-of-play log line */
    if (!stereo || configure_output(&tx, rate) != ESP_OK || i2s_channel_enable(tx) != ESP_OK) goto done;
    enabled = true;
    ESP_LOGI(TAG, "Playing Bluetooth audio: %u Hz, %u channel(s)", rate, channels);

    while (!interrupted()) {
        if (bt_sink_rate() != rate || bt_sink_channels() != channels) break;   /* reformatted: restart */
        size_t have = bt_sink_buffered();
        if (!bt_sink_active() && !have) {
            ok = true;   /* the phone stopped and everything it sent has been played */
            break;
        }
        if (!wait_while_paused()) break;
        if (buffering) {
            /* Gather a little audio first so the DAC is not starved by the next radio hiccup. The DAC plays
             * silence meanwhile (auto clear), so it stays clocked and unmuting later does not pop. */
            if (have < BT_PREBUFFER_MS * bytes_per_ms && bt_sink_active()) {
                set_state(AUDIO_LOADING);
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            buffering = false;
        }
        if (have > bt_sink_capacity() * BT_HIGH_PERCENT / 100) {
            /* The phone's clock runs a little faster than ours: drop a few ms to keep the delay bounded */
            size_t trim = BT_TRIM_MS * bytes_per_ms;
            while (trim) {
                size_t got = bt_sink_read(in, trim < sizeof(in) ? trim : sizeof(in), 0);
                if (!got) break;
                trim -= got < trim ? got : trim;
            }
        }
        size_t got = bt_sink_read(in, sizeof(in), 50);
        if (!got) {
            if (bt_sink_active()) buffering = true;   /* ran dry while the phone still plays: refill */
            continue;
        }
        size_t frames = got / frame_bytes;
        int gain = audio_volume() * audio_volume();
        size_t bytes = pcm_to_stereo16(in, frames, channels, 16, gain, stereo);
        for (size_t i = 0; i < frames * 2; i++) {
            int a = stereo[i] < 0 ? -stereo[i] : stereo[i];
            if (a > peak) peak = a;
        }
        gpio_set_level(PIN_PA_CTRL, 1);
        set_state(AUDIO_PLAYING);
        if (i2s_channel_write(tx, stereo, bytes, NULL, 200) != ESP_OK) goto done;
        frames_played += frames;
        atomic_store(&elapsed, frames_played / rate);
    }

done:
    ESP_LOGI(TAG, "Bluetooth audio ended: %llu frames played, peak %d, volume %d", frames_played, peak,
             audio_volume());
    gpio_set_level(PIN_PA_CTRL, 0);
    if (enabled) i2s_channel_disable(tx);
    if (tx) i2s_del_channel(tx);
    heap_caps_free(stereo);
    return ok;
}

/* Envelope (0..1) of the alarm beep pattern at `ms_x10` tenths of a millisecond into the current cycle:
 * 0 between beeps, 1 inside a beep, with short linear ramps at both ends of each beep */
static float alarm_envelope(unsigned ms_x10)
{
    float ms = ms_x10 / 10.0f;
    for (int b = 0; b < ALARM_BEEPS; b++) {
        float t = ms - b * ALARM_STEP_MS;   /* time into beep b */
        if (t < 0 || t >= ALARM_BEEP_MS) continue;
        float ramp = fminf(t, ALARM_BEEP_MS - t) / ALARM_RAMP_MS;
        return ramp < 1.0f ? ramp : 1.0f;
    }
    return 0.0f;
}

/* Plays the alarm beep pattern until a new request arrives or ALARM_MAX_S have passed. The samples are
 * generated one DMA block at a time; the volume is re-read for every block so the knob still works. */
static void play_alarm(void)
{
    static int16_t block[DMA_FRAMES * 2];   /* one block of 16-bit stereo; static: off the task stack */
    i2s_chan_handle_t tx = NULL;
    bool enabled = false;
    if (configure_output(&tx, ALARM_RATE) != ESP_OK || i2s_channel_enable(tx) != ESP_OK) goto done;
    enabled = true;
    gpio_set_level(PIN_PA_CTRL, 1);

    const float step = 2.0f * (float)M_PI * ALARM_HZ / ALARM_RATE;   /* phase advance per sample */
    const unsigned cycle = ALARM_RATE * ALARM_CYCLE_MS / 1000;       /* samples per pattern cycle */
    float phase = 0;
    unsigned pos = 0;   /* sample index within the cycle */
    for (uint32_t written = 0; written < ALARM_RATE * ALARM_MAX_S && !interrupted(); written += DMA_FRAMES) {
        /* Same loudness rule as music: gain is volume squared, out of 10000; half of full scale at most */
        float amplitude = 16384.0f * audio_volume() * audio_volume() / 10000.0f;
        for (int i = 0; i < DMA_FRAMES; i++) {
            float env = alarm_envelope(pos * 10000ULL / ALARM_RATE);   /* position in tenths of a ms */
            int16_t v = (int16_t)(amplitude * env * sinf(phase));
            block[2 * i] = block[2 * i + 1] = v;   /* same sample on both channels */
            phase += step;
            if (phase > 2.0f * (float)M_PI) phase -= 2.0f * (float)M_PI;
            if (++pos >= cycle) pos = 0;
        }
        if (i2s_channel_write(tx, block, sizeof(block), NULL, 200) != ESP_OK) break;
    }

done:
    gpio_set_level(PIN_PA_CTRL, 0);
    if (enabled) i2s_channel_disable(tx);
    if (tx) i2s_del_channel(tx);
}

/* Builds the play queue from the playable files in the folder holding `path` and points it at `path`.
 * The folder listing is reused as the queue: the playable entries are packed to the front of it. */
static void build_queue(const char *path)
{
    const char *slash = strrchr(path, '/');   /* audio_play() made sure there is one */
    const char *name = slash + 1;
    if (queue) library_free(queue);
    queue = NULL;
    int count = 0, index = 0;
    snprintf(queue_folder, sizeof(queue_folder), "%.*s", (int)(slash - path), path);

    lib_entry_t *entries;
    int n;
    if (library_list(queue_folder, MAX_QUEUE, &entries, &n) == ESP_OK) {
        for (int i = 0; i < n; i++) {
            if (entries[i].is_dir || !audio_is_supported(entries[i].name)) continue;
            if (!strcmp(entries[i].name, name)) index = count;
            entries[count++] = entries[i];   /* count <= i, so this only moves entries forward */
        }
        queue = entries;
        /* The chosen file must be in the list, or the queue would start on a different track */
        if (index >= count || strcmp(queue[index].name, name)) count = 0;
    }
    if (!count) {
        /* Folder unreadable, or the file is missing from the listing (name longer than lib_entry_t
         * holds, or beyond MAX_QUEUE entries): queue just this one file */
        if (!queue) queue = heap_caps_calloc(1, sizeof(*queue), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (queue) strlcpy(queue[0].name, name, sizeof(queue[0].name));
        count = queue ? 1 : 0;
        index = 0;
    }
    atomic_store(&queue_count, count);
    atomic_store(&queue_index, index);
}

/* Moves the queue to `index` and fills in the path and a fresh id for that track.
 * False if index is outside the queue (or the path would not fit). */
static bool select_track(int index, char *path, unsigned *id)
{
    if (!queue || index < 0 || index >= atomic_load(&queue_count)) return false;
    int len = snprintf(path, PATH_BYTES, "%s/%s", queue_folder, queue[index].name);
    if (len < 0 || len >= PATH_BYTES) return false;
    atomic_store(&queue_index, index);
    *id = atomic_fetch_add(&serial, 1) + 1;
    set_track(path, *id);
    return true;
}

/* Turns a request into the track to play. False if there is nothing to play (stop, or a skip past
 * either end of the queue). */
static bool resolve(const request_t *request, char *path, unsigned *id)
{
    int index = atomic_load(&queue_index);
    switch (request->type) {
    case REQ_PLAY:
        atomic_store(&source_kind, SRC_FILE);
        build_queue(request->path);
        strlcpy(path, request->path, PATH_BYTES);
        *id = request->id;
        /* audio_play() already published this track, but an auto-advance running at that moment may
         * have overwritten it; publish again so the UI shows the right one */
        set_track(path, *id);
        return true;
    case REQ_STREAM:
        /* A stream has no queue: next/previous do nothing while it plays */
        atomic_store(&source_kind, SRC_STREAM);
        atomic_store(&queue_count, 0);
        atomic_store(&queue_index, 0);
        strlcpy(path, request->path, PATH_BYTES);
        *id = request->id;
        set_track(path, *id);
        return true;
    case REQ_NEXT:
        return select_track(index + 1, path, id);
    case REQ_PREVIOUS:
        /* Like most players: early in a track go back one, later restart it. The first track
         * always restarts. */
        if (audio_elapsed_seconds() < RESTART_AFTER && index > 0) index--;
        return select_track(index, path, id);
    default:
        return false;
    }
}

/* The audio task: waits for a request, then plays tracks one after another along the queue until
 * the queue ends, a track list fails completely, or a new request interrupts it. */
static void audio_task(void *arg)
{
    /* Static: kept off the task stack, which the decoders need */
    static request_t request;
    static char path[PATH_BYTES];
    for (;;) {
        xQueueReceive(requests, &request, portMAX_DELAY);
        if (request.type == REQ_ALARM) {
            /* The music (if any) was interrupted by this request and is not resumed afterwards */
            set_state(AUDIO_IDLE);
            play_alarm();
            continue;
        }
        if (request.type == REQ_BT) {
            /* Drop audio that piled up before playback was requested, then play until the phone stops */
            bt_sink_flush();
            atomic_store(&queue_count, 0);
            atomic_store(&queue_index, 0);
            atomic_store(&elapsed, 0);
            set_state(AUDIO_LOADING);
            /* A format change (or a failed I2S start) ends play_bt() early; retry a few times, then give up */
            for (int tries = 0; tries < 5 && !play_bt() && !interrupted() && bt_sink_active(); tries++)
                vTaskDelay(pdMS_TO_TICKS(50));
            if (!interrupted()) set_state(AUDIO_IDLE);
            continue;
        }
        unsigned id;
        audio_state_t previous = atomic_load(&state);
        if (!resolve(&request, path, &id)) {
            /* Nothing new to play. Any track that was running has been interrupted by this request,
             * so report idle; but keep a "finished"/"error" result visible if playback had already
             * ended (e.g. "next" tapped after the last track finished). */
            bool was_active = previous == AUDIO_PLAYING || previous == AUDIO_PAUSED || previous == AUDIO_LOADING;
            set_state(request.type == REQ_STOP || was_active ? AUDIO_IDLE : previous);
            continue;
        }
        int failures = 0;   /* consecutive tracks that could not be played */
        for (;;) {
            atomic_store(&elapsed, 0);
            set_state(AUDIO_LOADING);
            bool ok = play_track(path, id, request.type == REQ_STREAM);
            audio_art_clear();
            if (interrupted()) break;   /* a new request is waiting: handle it in the outer loop */
            if (request.type == REQ_STREAM) {
                /* A stream only ends when it fails (it reconnects by itself on short drops) */
                set_state(AUDIO_ERROR);
                break;
            }
            /* Auto-advance. Unplayable files are skipped, but if every file in the queue failed in a
             * row, stop instead of cycling through errors. */
            failures = ok ? 0 : failures + 1;
            if (failures >= atomic_load(&queue_count) ||
                !select_track(atomic_load(&queue_index) + 1, path, &id)) {
                set_state(ok ? AUDIO_FINISHED : AUDIO_ERROR);
                break;
            }
        }
    }
}

/* Registers only the codecs and containers the player uses, instead of
 * esp_audio_dec_register_default(), so unused codecs are not linked into the firmware. */
static esp_err_t register_decoders(void)
{
    esp_audio_err_t (*const registrations[])(void) = {
        /* frame decoders */
        esp_mp3_dec_register, esp_aac_dec_register, esp_flac_dec_register, esp_vorbis_dec_register,
        esp_opus_dec_register, esp_pcm_dec_register, esp_adpcm_dec_register, esp_g711a_dec_register,
        esp_g711u_dec_register, esp_alac_dec_register,
        /* container parsers for the simple decoder (MP3/AAC/FLAC parsers are built in) */
        esp_wav_dec_register, esp_m4a_dec_register, esp_ogg_dec_register,
    };
    for (size_t i = 0; i < sizeof(registrations) / sizeof(registrations[0]); i++) {
        esp_audio_err_t ret = registrations[i]();
        if (ret != ESP_AUDIO_ERR_OK && ret != ESP_AUDIO_ERR_ALREADY_EXIST) return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t audio_init(void)
{
    /* PA_CTRL drives the DAC's soft-mute (XSMT): low = muted, the default until audio is written */
    const gpio_config_t mute = {.pin_bit_mask = 1ULL << PIN_PA_CTRL, .mode = GPIO_MODE_OUTPUT};
    esp_err_t err = gpio_config(&mute);
    if (err != ESP_OK) return err;
    gpio_set_level(PIN_PA_CTRL, 0);
    err = register_decoders();
    if (err != ESP_OK) return err;

    track_lock = xSemaphoreCreateMutex();
    requests = xQueueCreate(4, sizeof(request_t));
    // Decoders need about 20 KB of stack (esp_audio_codec README).
    if (!track_lock || !requests ||
        xTaskCreatePinnedToCore(audio_task, "audio", 24 * 1024, NULL, 6, NULL, 1) != pdPASS) {
        if (requests) vQueueDelete(requests);
        if (track_lock) vSemaphoreDelete(track_lock);
        requests = NULL;
        track_lock = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
