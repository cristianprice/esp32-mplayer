/* Spectrum visualiser feed: PCM tap + analysis task. See viz.h.
 *
 * Tasks and sharing:
 *  - The audio task is the only writer of the ring: it stores the samples, then publishes the new total with a
 *    release store to `written`. The analysis task reads `written` (acquire), copies the window it wants and
 *    re-reads `written` to make sure the writer did not lap it meanwhile (then the frame is skipped). No lock,
 *    so the audio task never waits on the visualiser.
 *  - The analysis task alone owns the spectrum_t. The published bars and the timing stats are guarded by a
 *    spinlock held only for a 64-byte copy.
 *  - viz_start()/viz_stop() and the lazy set-up run in the LVGL task only.
 *
 * Memory: everything in PSRAM (ring 32 KB, spectrum state ~19 KB, window copy 2 KB, task stack 4 KB), allocated
 * on the first start and never freed, because the audio task may be inside viz_tap() at any time. The task may
 * have its stack in PSRAM because it never touches the SPI flash: no NVS, no logging, only maths,
 * atomics and a spinlock (IDF asserts if a task with a PSRAM stack writes the flash). */
#include <stdatomic.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "viz.h"

/* Mono samples (power of two): ~740 ms at 44.1 kHz (64 KB PSRAM). The delay can reach bt.c's 280 ms buffer plus
 * the 180 ms sink latency output_delay_us() adds, ~500 ms at 48 kHz, and must stay under MAX_DELAY. */
#define RING        32768
#define FRAME_MS    40      /* analysis period: 25 frames a second */
#define TASK_PRIO   2       /* below LVGL (4) and audio (6): the bars give way to everything else */
#define TASK_STACK  4096    /* PSRAM, so generous: float maths + libm, never measured on the device */
#define STALE_TICKS 4       /* ticks without new samples before the bars fall (pause, rebuffering) */
/* The window must be copied out before the writer comes round again: keep this much of the ring free */
#define MAX_DELAY   (RING - SPECTRUM_N - 4096)

static const char *TAG = "viz";

static int16_t *ring;                 /* mono PCM, PSRAM */
static atomic_uint written;           /* samples ever written to the ring (wraps; only differences matter) */
static atomic_uint tap_rate;          /* sample rate of the newest samples */
static atomic_uint tap_delay;         /* samples not heard yet at the time of the newest chunk */
static atomic_bool tap_on;            /* the audio task copies samples only while set */
static atomic_bool running;           /* the analysis task loops while set */

static spectrum_t *spec;              /* analysis state, PSRAM; analysis task only */
static int16_t *window;               /* SPECTRUM_N samples copied out of the ring, PSRAM */
static TaskHandle_t task;
static int users;                     /* viz_start() count; LVGL task only */

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static viz_bars_t bars;               /* guarded by lock */
static uint32_t stat_sum_us, stat_max_us, stat_frames;   /* guarded by lock */

void viz_tap(const int16_t *stereo, size_t frames, unsigned rate, size_t delay_frames)
{
    if (!atomic_load_explicit(&tap_on, memory_order_acquire)) return;
    unsigned w = atomic_load_explicit(&written, memory_order_relaxed);   /* we are the only writer */
    if (frames > RING) {   /* only the newest RING samples can be kept anyway */
        stereo += 2 * (frames - RING);
        w += frames - RING;
        frames = RING;
    }
    for (size_t i = 0; i < frames; i++)
        ring[(w + i) & (RING - 1)] = (int16_t)((stereo[2 * i] + stereo[2 * i + 1]) >> 1);
    atomic_store_explicit(&tap_rate, rate, memory_order_relaxed);
    atomic_store_explicit(&tap_delay, delay_frames, memory_order_relaxed);
    atomic_store_explicit(&written, w + frames, memory_order_release);
}

/* Copies the SPECTRUM_N samples that are being heard now into `window`. False if there is not enough audio
 * since the start yet, or if the writer overwrote part of the window while it was being copied. */
static bool copy_window(unsigned w, unsigned since)
{
    unsigned delay = atomic_load_explicit(&tap_delay, memory_order_relaxed);
    if (delay > MAX_DELAY) delay = MAX_DELAY;
    if (w - since < delay + SPECTRUM_N) return false;   /* older samples are from before this start: stale */
    unsigned start = w - delay - SPECTRUM_N;
    for (int i = 0; i < SPECTRUM_N; i++) window[i] = ring[(start + i) & (RING - 1)];
    return atomic_load_explicit(&written, memory_order_acquire) - start <= RING;
}

/* Converts the animated bars to bytes and publishes them */
static void publish(bool zero)
{
    viz_bars_t out = {0};
    if (!zero) {
        for (int b = 0; b < VIZ_BANDS; b++) {
            out.level[b] = (uint8_t)(spec->level[b] * 255.0f + 0.5f);
            out.peak[b] = (uint8_t)(spec->peak[b] * 255.0f + 0.5f);
        }
    }
    portENTER_CRITICAL(&lock);
    bars = out;
    portEXIT_CRITICAL(&lock);
}

static void analysis_task(void *arg)
{
    float bands[SPECTRUM_BANDS] = {0};
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);   /* parked until viz_start() */
        spectrum_reset(spec);
        unsigned since = atomic_load_explicit(&written, memory_order_acquire);
        unsigned last = since;
        int stale = 0;   /* ticks in a row without new samples */
        memset(bands, 0, sizeof(bands));
        TickType_t wake = xTaskGetTickCount();
        while (atomic_load(&running)) {
            xTaskDelayUntil(&wake, pdMS_TO_TICKS(FRAME_MS));
            int64_t t0 = esp_timer_get_time();
            unsigned w = atomic_load_explicit(&written, memory_order_acquire);
            unsigned rate = atomic_load_explicit(&tap_rate, memory_order_relaxed);
            if (rate && rate != spec->rate) spectrum_set_rate(spec, rate);
            /* The audio task writes one decoded frame at a time, and some are longer than a tick (HE-AAC ~46 ms,
             * FLAC ~93 ms): a tick without new samples keeps the last result. Only several in a row (paused,
             * rebuffering, stopped) count as silence, so the bars fall instead of re-analysing old audio. */
            if (w != last) {
                stale = 0;
                if (copy_window(w, since)) spectrum_analyse(spec, window, bands);
            } else if (++stale >= STALE_TICKS) {
                memset(bands, 0, sizeof(bands));
            }
            last = w;
            spectrum_animate(spec, bands, FRAME_MS);
            publish(false);
            uint32_t us = (uint32_t)(esp_timer_get_time() - t0);
            portENTER_CRITICAL(&lock);
            stat_sum_us += us;
            if (us > stat_max_us) stat_max_us = us;
            stat_frames++;
            portEXIT_CRITICAL(&lock);
        }
        publish(true);
    }
}

/* First start: PSRAM buffers and the task. On failure everything stays NULL and the visualiser shows nothing. */
static bool set_up(void)
{
    if (task) return true;
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    if (!ring) ring = heap_caps_calloc(RING, sizeof(*ring), caps);
    if (!spec) spec = heap_caps_malloc(sizeof(*spec), caps);
    if (!window) window = heap_caps_malloc(SPECTRUM_N * sizeof(*window), caps);
    if (!ring || !spec || !window) {
        ESP_LOGE(TAG, "no PSRAM for the visualiser");
        return false;
    }
    spectrum_init(spec);
    if (xTaskCreatePinnedToCoreWithCaps(analysis_task, "viz", TASK_STACK, NULL, TASK_PRIO, &task, tskNO_AFFINITY,
                                        caps) != pdPASS) {
        ESP_LOGE(TAG, "cannot create the analysis task");
        task = NULL;
        return false;
    }
    return true;
}

void viz_start(void)
{
    if (users++ || !set_up()) return;
    atomic_store(&running, true);
    atomic_store_explicit(&tap_on, true, memory_order_release);   /* ring is set: the tap may use it now */
    xTaskNotifyGive(task);
}

void viz_stop(void)
{
    if (!users || --users) return;
    atomic_store(&tap_on, false);
    atomic_store(&running, false);   /* the task publishes zeros and parks within one frame */
}

void viz_get(viz_bars_t *out)
{
    portENTER_CRITICAL(&lock);
    *out = bars;
    portEXIT_CRITICAL(&lock);
}

void viz_take_stats(unsigned *avg_us, unsigned *max_us, unsigned *frames)
{
    portENTER_CRITICAL(&lock);
    *frames = stat_frames;
    *avg_us = stat_frames ? stat_sum_us / stat_frames : 0;
    *max_us = stat_max_us;
    stat_sum_us = stat_max_us = stat_frames = 0;
    portEXIT_CRITICAL(&lock);
}
