/* Video sound track: packet ring, decoding on the audio task, audio clock. See av_audio.h.
 *
 * Session life cycle (all transitions under av_lock):
 *   av_audio_open   active = true, ring created, request posted to the audio task
 *   av_audio_run    returns at once unless active; running = true while it plays; done = true when it ends
 *   av_audio_close  active = false; if the consumer runs, audio_stop() interrupts it and close waits for
 *                   running to drop; then the ring is freed. A request still queued finds active false and
 *                   returns without touching the ring.
 */
#include <stdatomic.h>
#include <string.h>
#include "esp_audio_simple_dec.h"
#include "esp_aac_dec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"
#include "audio.h"
#include "av_audio.h"
#include "avsync.h"
#include "output.h"
#include "pcm.h"

#define DECODE_BYTES   (8 * 1024)   /* initial decoder output buffer, grown on demand */
#define CLOSE_WAIT_MS  2000         /* longest wait for the audio task to let go (one output write) */
#define PRIME_WAIT_MS  3000         /* the producer primes within this long, or the sound track is given up */
#define SLICE_MS       10           /* PCM per output write (see play_pcm) */

static const char *TAG = "av_audio";

static portMUX_TYPE av_lock = portMUX_INITIALIZER_UNLOCKED;
static bool active;                  /* a sound track is open (between av_audio_open and av_audio_close) */
static bool running;                 /* the audio task is inside av_audio_run() for it */
static bool done;                    /* it ended (end of data, error, interrupted) */
static bool primed, eof, paused;
static RingbufHandle_t ring;
static av_audio_format_t fmt;
static aac_asc_t asc;                /* AAC: parsed config, for the ADTS headers */
static uint8_t *pending_item;        /* producer: ring item reserved by push_begin (header room included) */
static size_t pending_len;           /* ... and its payload length */
static avclock_t clock_;             /* guarded by av_lock */

/* ------------------------------------------------------------------ producer / control side */

esp_err_t av_audio_open(const av_audio_format_t *f)
{
    av_audio_close();
    if (f->codec == AV_CODEC_PCM && (!pcm_supported_bits(f->bits) || !f->channels)) return ESP_ERR_NOT_SUPPORTED;
    if (!f->sample_rate && f->codec == AV_CODEC_PCM) return ESP_ERR_NOT_SUPPORTED;
    aac_asc_t a = {0};
    if (f->codec == AV_CODEC_AAC && (!aac_asc_parse(f->asc, f->asc_len, &a) || !a.chan_config)) {
        return ESP_ERR_NOT_SUPPORTED;   /* no usable config, or channels in a program config element */
    }

    /* Room for AV_AUDIO_AHEAD_MS with 50 % headroom (ring item headers, bitrate peaks) */
    uint64_t want = (uint64_t)f->byte_rate * AV_AUDIO_AHEAD_MS * 3 / 2 / 1000;
    size_t size = want < AV_AUDIO_RING_MIN ? AV_AUDIO_RING_MIN : want > AV_AUDIO_RING_MAX ? AV_AUDIO_RING_MAX : want;
    RingbufHandle_t r = xRingbufferCreateWithCaps(size, RINGBUF_TYPE_NOSPLIT, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!r) return ESP_ERR_NO_MEM;

    portENTER_CRITICAL(&av_lock);
    fmt = *f;
    asc = a;
    pending_item = NULL;
    ring = r;
    active = true;
    running = done = primed = eof = paused = false;
    avclock_init(&clock_, f->sample_rate, f->start_us);
    portEXIT_CRITICAL(&av_lock);

    esp_err_t err = audio_play_video_sound();
    if (err != ESP_OK) av_audio_close();
    ESP_LOGI(TAG, "sound track: codec %d, %u Hz, %u ch, ring %u KB", f->codec, (unsigned)f->sample_rate,
             f->channels, (unsigned)(size / 1024));
    return err;
}

void av_audio_close(void)
{
    portENTER_CRITICAL(&av_lock);
    bool was_active = active, was_running = running;
    active = false;
    portEXIT_CRITICAL(&av_lock);
    if (!was_active && !ring) return;

    /* Interrupt the decode loop at once (it may be waiting in an output write) */
    if (was_running) audio_stop();
    for (int waited = 0; waited < CLOSE_WAIT_MS; waited += 5) {
        portENTER_CRITICAL(&av_lock);
        bool r = running;
        portEXIT_CRITICAL(&av_lock);
        if (!r) break;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    portENTER_CRITICAL(&av_lock);
    bool still = running;
    RingbufHandle_t r = still ? NULL : ring;
    if (!still) ring = NULL;
    portEXIT_CRITICAL(&av_lock);
    if (still) {
        /* Never free the ring under the consumer's feet; leaking it once is the lesser evil */
        ESP_LOGE(TAG, "audio task did not stop; sound ring leaked");
        return;
    }
    if (r) vRingbufferDeleteWithCaps(r);
}

/* AAC items carry an ADTS header in front of the raw frame; the producer only sees the payload part */
static size_t header_room(void)
{
    return fmt.codec == AV_CODEC_AAC ? AAC_ADTS_HEADER : 0;
}

void *av_audio_push_begin(size_t len)
{
    void *p = NULL;
    if (!ring || !active || len == 0 || len > AV_AUDIO_ITEM_MAX) return NULL;
    if (xRingbufferSendAcquire(ring, &p, len + header_room(), 0) != pdTRUE) return NULL;
    pending_item = p;
    pending_len = len;
    return (uint8_t *)p + header_room();
}

void av_audio_push_end(void *payload)
{
    if (!ring || !pending_item || payload != pending_item + header_room()) return;
    if (fmt.codec == AV_CODEC_AAC && !aac_adts_header(&asc, pending_len, pending_item)) {
        memset(pending_item, 0, AAC_ADTS_HEADER);   /* no sync word: the parser skips this frame */
    }
    xRingbufferSendComplete(ring, pending_item);
    pending_item = NULL;
}

void av_audio_primed(void)
{
    portENTER_CRITICAL(&av_lock);
    primed = true;
    portEXIT_CRITICAL(&av_lock);
}

void av_audio_eof(void)
{
    portENTER_CRITICAL(&av_lock);
    eof = primed = true;
    portEXIT_CRITICAL(&av_lock);
}

bool av_audio_clock_us(int64_t *us)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&av_lock);
    bool ok = active && !done && clock_.started;
    if (ok) *us = avclock_now(&clock_, now);
    portEXIT_CRITICAL(&av_lock);
    return ok;
}

bool av_audio_done(void)
{
    portENTER_CRITICAL(&av_lock);
    bool d = done;
    portEXIT_CRITICAL(&av_lock);
    return d;
}

void av_audio_pause(bool pause)
{
    portENTER_CRITICAL(&av_lock);
    paused = pause;
    portEXIT_CRITICAL(&av_lock);
}

/* ------------------------------------------------------------------ consumer (audio task) */

/* Snapshot of the flags the decode loop polls */
static void flags(bool *act, bool *pri, bool *end, bool *pau)
{
    portENTER_CRITICAL(&av_lock);
    *act = active;
    *pri = primed;
    *end = eof;
    *pau = paused;
    portEXIT_CRITICAL(&av_lock);
}

/* Grows a PSRAM buffer to at least `needed` bytes (contents kept); false if out of memory */
static bool grow(void **buf, size_t *cap, size_t needed)
{
    if (needed <= *cap) return true;
    void *p = heap_caps_realloc(*buf, needed, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) return false;
    *buf = p;
    *cap = needed;
    return true;
}

typedef struct {
    esp_audio_simple_dec_handle_t dec;
    void *decoded, *stereo;
    size_t decoded_cap, stereo_cap;
    bool out_open;       /* output_open() was called (output_close() is due) */
    unsigned rate, channels, bits;
} play_t;

/* Converts `frames` of PCM (little-endian, p->bits/p->channels) to stereo, plays them and moves the clock.
 * The output is opened on the first call, at the rate known by then. */
static esp_err_t play_pcm(play_t *p, const uint8_t *pcm, size_t frames)
{
    if (!p->out_open) {
        esp_err_t err = output_open(p->rate);
        p->out_open = true;
        if (err != ESP_OK) return err;
        ESP_LOGI(TAG, "playing %u Hz, %u bit, %u ch%s", p->rate, p->bits, p->channels,
                 output_is_bluetooth() ? " to Bluetooth" : "");
        /* Decoders may report a rate other than the container's (e.g. implicit HE-AAC): clock in that rate */
        portENTER_CRITICAL(&av_lock);
        clock_.rate = p->rate;
        portEXIT_CRITICAL(&av_lock);
    }
    if (!grow(&p->stereo, &p->stereo_cap, frames * 2 * sizeof(int16_t))) return ESP_ERR_NO_MEM;
    pcm_to_stereo16(pcm, frames, p->channels, p->bits, PCM_UNITY_GAIN, p->stereo);

    /* Written in slices of about SLICE_MS, re-anchoring the clock after each: the clock may only run ahead
     * of its last anchor by the output delay, so one long write (an AAC frame is 23-46 ms, a PCM item 50 ms)
     * would make it stall and then jump. */
    size_t slice = p->rate * SLICE_MS / 1000;
    if (slice == 0) slice = 1;
    int16_t *s = p->stereo;
    for (size_t left = frames; left;) {
        size_t n = left < slice ? left : slice;
        esp_err_t err = output_write(s, n);
        if (err != ESP_OK) return err;
        uint32_t delay = output_delay_us();
        int64_t now = esp_timer_get_time();
        portENTER_CRITICAL(&av_lock);
        avclock_written(&clock_, n, delay, now);
        portEXIT_CRITICAL(&av_lock);
        s += 2 * n;
        left -= n;
    }
    return ESP_OK;
}

/* Decodes one queued packet (MP3/AAC) and plays what comes out */
static esp_err_t play_packet(play_t *p, uint8_t *data, size_t len, bool (*interrupted)(void))
{
    if (fmt.codec == AV_CODEC_PCM) {
        unsigned fb = fmt.channels * (fmt.bits / 8);
        pcm_normalize(data, len, fmt.bits, fmt.big_endian, fmt.signed8);
        return play_pcm(p, data, len / fb);
    }
    esp_audio_simple_dec_raw_t raw = {.buffer = data, .len = len};
    while (raw.len && !interrupted()) {
        esp_audio_simple_dec_out_t out = {.buffer = p->decoded, .len = p->decoded_cap};
        esp_audio_err_t ret = esp_audio_simple_dec_process(p->dec, &raw, &out);
        if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
            if (!grow(&p->decoded, &p->decoded_cap, out.needed_size)) return ESP_ERR_NO_MEM;
            continue;
        }
        if (ret != ESP_AUDIO_ERR_OK || raw.consumed > raw.len) {
            /* One damaged frame should not end the sound track: drop the rest of this packet */
            ESP_LOGW(TAG, "decode error %d, packet of %u bytes dropped", ret, (unsigned)len);
            return ESP_OK;
        }
        raw.buffer += raw.consumed;
        raw.len -= raw.consumed;
        if (!out.decoded_size) {
            if (!raw.consumed) break;   /* parser wants more data: the next packet brings it */
            continue;
        }
        if (!p->out_open) {
            esp_audio_simple_dec_info_t info = {0};
            if (esp_audio_simple_dec_get_info(p->dec, &info) != ESP_AUDIO_ERR_OK || !info.sample_rate ||
                !info.channel || !pcm_supported_bits(info.bits_per_sample)) {
                ESP_LOGW(TAG, "unsupported decoder output");
                return ESP_ERR_NOT_SUPPORTED;
            }
            p->rate = info.sample_rate;
            p->channels = info.channel;
            p->bits = info.bits_per_sample;
        }
        size_t fb = p->channels * (p->bits / 8);
        if (out.decoded_size > out.len || out.decoded_size % fb) return ESP_FAIL;
        esp_err_t err = play_pcm(p, p->decoded, out.decoded_size / fb);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

void av_audio_run(bool (*interrupted)(void))
{
    portENTER_CRITICAL(&av_lock);
    bool go = active && ring;
    if (go) running = true;
    portEXIT_CRITICAL(&av_lock);
    if (!go) return;   /* closed before the request was picked up */

    play_t p = {.decoded_cap = DECODE_BYTES, .rate = fmt.sample_rate, .channels = fmt.channels, .bits = fmt.bits};
    bool act, pri, end, pau, ok = false, was_paused = false;
    esp_aac_dec_cfg_t aac = ESP_AAC_DEC_CONFIG_DEFAULT();
    esp_audio_simple_dec_cfg_t cfg = {0};

    /* Wait for the producer's prebuffer, so the output does not start and then starve */
    for (int waited = 0;; waited += 10) {
        flags(&act, &pri, &end, &pau);
        if (!act || interrupted() || pri) break;
        if (waited > PRIME_WAIT_MS) {
            ESP_LOGW(TAG, "no sound data arrived");
            goto out;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (fmt.codec != AV_CODEC_PCM) {
        p.decoded = heap_caps_malloc(p.decoded_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (fmt.codec == AV_CODEC_MP3) {
            cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;   /* the MP3 parser copes with any packet split */
        } else {
            /* AAC frames arrive with the ADTS header push_end added: the same parser + decoder as .aac files
             * and radio. AAC+ is on so HE-AAC (SBR) plays at its full rate instead of muffled at half. */
            aac.aac_plus_enable = true;
            cfg.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
            cfg.dec_cfg = &aac;
            cfg.cfg_size = sizeof(aac);
        }
        if (!p.decoded || esp_audio_simple_dec_open(&cfg, &p.dec) != ESP_AUDIO_ERR_OK) {
            ESP_LOGW(TAG, "decoder open failed");
            goto out;
        }
    }

    for (;;) {
        flags(&act, &pri, &end, &pau);
        if (!act || interrupted()) break;
        if (pau != was_paused) {
            /* Pause: mute / hold the output and freeze the clock, so the picture stops with the sound */
            if (p.out_open) output_pause(pau);
            int64_t now = esp_timer_get_time();
            portENTER_CRITICAL(&av_lock);
            avclock_pause(&clock_, pau, now);
            portEXIT_CRITICAL(&av_lock);
            was_paused = pau;
        }
        if (pau) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        size_t len = 0;
        uint8_t *item = xRingbufferReceive(ring, &len, pdMS_TO_TICKS(20));
        if (!item) {
            if (end) {
                ok = true;   /* everything played */
                break;
            }
            continue;        /* starved: the output plays silence and the clock waits */
        }
        esp_err_t err = play_packet(&p, item, len, interrupted);
        vRingbufferReturnItem(ring, item);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "sound track stopped: %s", esp_err_to_name(err));
            break;
        }
    }
    if (ok && p.out_open && !interrupted()) output_finish();

out:
    if (p.out_open) output_close(!ok);
    if (p.dec) esp_audio_simple_dec_close(p.dec);
    heap_caps_free(p.decoded);
    heap_caps_free(p.stereo);
    portENTER_CRITICAL(&av_lock);
    running = false;
    done = true;
    portEXIT_CRITICAL(&av_lock);
    ESP_LOGI(TAG, "sound track %s", ok ? "finished" : "stopped");
}
