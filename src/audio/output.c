/* Audio output: onboard DAC or Bluetooth sink. See output.h.
 *
 * Only the audio task calls in here, so the state below needs no lock (on_bt is atomic because the UI and
 * the Bluetooth module read it). The I2S channel and its DMA buffers (internal RAM) are allocated once at
 * boot, before Bluetooth starts; the resampler output buffer is PSRAM. Every chunk is also offered to the
 * spectrum visualiser (viz.h) before the volume is applied; that call never waits. */
#include <stdatomic.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "audio.h"
#include "bt.h"
#include "output.h"
#include "pcm.h"
#include "pins.h"
#include "viz.h"

#define DMA_COUNT      6            /* I2S DMA descriptors ... */
#define DMA_FRAMES     240          /* ... of this many stereo frames each (~33 ms of buffering at 44.1 kHz) */
#define BT_WAIT_MS     20           /* one wait for room in the Bluetooth buffer */
#define BT_STALL_MS    500          /* buffer not draining for this long: the sink stopped taking audio */
/* Estimated delay between PCM leaving bt.c's buffer and the headphones playing it (SBC encoding, A2DP packet
 * queue, the sink's own jitter buffer); typical sinks are 150-250 ms. Used by output_delay_us() for the video
 * audio clock, so lips stay in sync on Bluetooth. */
#define BT_SINK_LATENCY_MS 180

typedef enum { ROUTE_NONE, ROUTE_DAC, ROUTE_BT } route_t;

static const char *TAG = "output";

static bool (*stop_requested)(void);
static route_t route;
static unsigned rate;                 /* sample rate of the PCM given to output_write() */
static i2s_chan_handle_t tx;          /* DAC channel, created at boot and kept */
static unsigned dac_rate;             /* rate its clock is set to */
static bool dac_running;              /* enabled (routed to the DAC) */
static pcm_resampler_t resampler;     /* rate -> BT_SAMPLE_RATE while routed to Bluetooth */
static int16_t *resampled;            /* resampler output, PSRAM; grown on demand and kept */
static size_t resampled_frames;
/* Set when the Bluetooth buffer stopped draining; audio goes to the DAC until it drains again */
static bool bt_stalled;
static atomic_bool on_bt;

/* Creates the I2S TX channel once, at boot. It is kept for good because its DMA buffers (~6 KB of internal,
 * DMA-capable RAM) can no longer be allocated once the Bluetooth controller is running: creating the channel
 * per track failed with ESP_ERR_NO_MEM while Bluetooth was on. The DAC is always fed 16-bit stereo. */
static esp_err_t dac_create(void)
{
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_desc_num = DMA_COUNT;
    channel.dma_frame_num = DMA_FRAMES;
    channel.auto_clear_after_cb = true;   /* play silence, not stale samples, if decoding falls behind */
    esp_err_t err = i2s_new_channel(&channel, &tx, NULL);
    if (err != ESP_OK) return err;
    const i2s_std_config_t config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,   /* the PCM5100A makes its own clock from BCK */
            .bclk = PIN_I2S_BCK,
            .ws = PIN_I2S_WS,
            .dout = PIN_I2S_DO,
            .din = I2S_GPIO_UNUSED,
        },
    };
    dac_rate = 44100;
    err = i2s_channel_init_std_mode(tx, &config);
    if (err != ESP_OK) {
        i2s_del_channel(tx);
        tx = NULL;
    }
    return err;
}

/* Starts the channel at the stream's rate (the clock can only be changed while the channel is stopped) */
static esp_err_t dac_open(void)
{
    if (!tx) return ESP_ERR_INVALID_STATE;
    esp_err_t err = ESP_OK;
    if (dac_rate != rate) {
        const i2s_std_clk_config_t clock = I2S_STD_CLK_DEFAULT_CONFIG(rate);
        err = i2s_channel_reconfig_std_clock(tx, &clock);
        if (err == ESP_OK) dac_rate = rate;
    }
    if (err == ESP_OK) err = i2s_channel_enable(tx);
    if (err == ESP_OK) dac_running = true;
    return err;
}

/* Mutes first (no pop), then stops the channel */
static void dac_close(void)
{
    gpio_set_level(PIN_PA_CTRL, 0);
    if (!dac_running) return;
    i2s_channel_disable(tx);
    dac_running = false;
}

/* Where the next chunk should go */
static route_t wanted_route(void)
{
    if (!bt_audio_ready()) {
        bt_stalled = false;
        return ROUTE_DAC;
    }
    if (bt_stalled && bt_audio_queued() < bt_audio_capacity() / 2) {
        bt_stalled = false;
        ESP_LOGI(TAG, "Bluetooth buffer drains again");
    }
    return bt_stalled ? ROUTE_DAC : ROUTE_BT;
}

static esp_err_t set_route(route_t r)
{
    if (r == route) return ESP_OK;
    if (route == ROUTE_DAC) dac_close();
    if (route != ROUTE_NONE) ESP_LOGI(TAG, "Switching output to %s", r == ROUTE_BT ? "Bluetooth" : "the DAC");
    route = r;
    atomic_store(&on_bt, r == ROUTE_BT);
    if (r == ROUTE_DAC) {
        esp_err_t err = dac_open();
        if (err != ESP_OK) route = ROUTE_NONE;
        return err;
    }
    gpio_set_level(PIN_PA_CTRL, 0);   /* DAC muted while the sink plays */
    pcm_resampler_init(&resampler, rate, BT_SAMPLE_RATE);
    return ESP_OK;
}

void output_init(bool (*should_stop)(void))
{
    stop_requested = should_stop;
    esp_err_t err = dac_create();
    if (err != ESP_OK) ESP_LOGE(TAG, "DAC channel: %s", esp_err_to_name(err));
}

esp_err_t output_open(unsigned sample_rate)
{
    rate = sample_rate;
    route = ROUTE_NONE;
    bt_stalled = false;
    esp_err_t err = set_route(wanted_route());
    if (err == ESP_OK && route == ROUTE_BT) ESP_LOGI(TAG, "Playing to Bluetooth (%u Hz -> %u Hz)", rate, BT_SAMPLE_RATE);
    return err;
}

/* Resamples to 44.1 kHz and queues the chunk for the sink, waiting for room as needed */
static esp_err_t write_bt(const int16_t *pcm, size_t frames)
{
    size_t room = pcm_resample_max_out(&resampler, frames);
    if (room > resampled_frames) {
        int16_t *bigger = heap_caps_realloc(resampled, room * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!bigger) return ESP_ERR_NO_MEM;
        resampled = bigger;
        resampled_frames = room;
    }
    size_t left = pcm_resample(&resampler, pcm, frames, resampled);
    const int16_t *p = resampled;
    int64_t waiting_since = 0;
    while (left && !stop_requested()) {
        /* Link dropped or stream suspended: the rest of this chunk is lost, the next one goes to the DAC */
        if (!bt_audio_ready()) break;
        size_t done = bt_audio_write(p, left, BT_WAIT_MS);
        if (done) {
            p += 2 * done;
            left -= done;
            waiting_since = 0;
            continue;
        }
        int64_t now = esp_timer_get_time();
        if (!waiting_since) {
            waiting_since = now;
        } else if (now - waiting_since > BT_STALL_MS * 1000LL) {
            ESP_LOGW(TAG, "Bluetooth buffer not draining for %d ms, using the DAC", BT_STALL_MS);
            bt_stalled = true;
            break;
        }
    }
    return ESP_OK;
}

esp_err_t output_write(int16_t *pcm, size_t frames)
{
    esp_err_t err = set_route(wanted_route());
    if (err != ESP_OK) return err;
    /* Visualiser feed, at unity gain so the bars do not follow the knob. The delay (from the newest sample, the
     * end of this chunk) is the chunk itself plus what is queued ahead of it. That queue is output_delay_us(),
     * the same estimate the video audio clock uses (DAC DMA ring, or bt.c's buffer plus the sink latency), so
     * bars and video pictures agree with what is heard; converted to frames at `rate`. */
    size_t queued = (size_t)((uint64_t)output_delay_us() * rate / 1000000);
    viz_tap(pcm, frames, rate, queued + frames);
    /* The gain is the volume squared (0..10000), a rough match for how loudness is perceived. A sink with
     * absolute volume gets full scale and sets its own level from what bt.c sends it. */
    if (route != ROUTE_BT || !bt_volume_absolute()) pcm_apply_gain(pcm, frames * 2, audio_volume() * audio_volume());
    if (route == ROUTE_BT) return write_bt(pcm, frames);
    /* Unmute the amplifier only once real audio is about to be written, to avoid pops */
    gpio_set_level(PIN_PA_CTRL, 1);
    return i2s_channel_write(tx, pcm, frames * 2 * sizeof(int16_t), NULL, 200);
}

void output_pause(bool pause)
{
    if (pause) gpio_set_level(PIN_PA_CTRL, 0);   /* unmuted again by the next DAC write */
    bt_audio_hold(pause);
}

void output_finish(void)
{
    if (route != ROUTE_DAC) return;
    /* Push a full DMA ring of silence so the final samples play before muting */
    static int16_t silence[DMA_FRAMES * 2];   /* static: zeroed, off the task stack */
    for (int i = 0; i < DMA_COUNT && !stop_requested(); i++)
        if (i2s_channel_write(tx, silence, sizeof(silence), NULL, 200) != ESP_OK) break;
}

void output_close(bool discard)
{
    dac_close();
    bt_audio_hold(false);
    if (discard) bt_audio_flush();
    route = ROUTE_NONE;
}

bool output_is_bluetooth(void)
{
    return atomic_load(&on_bt);
}

uint32_t output_delay_us(void)
{
    if (route == ROUTE_BT) {
        /* bt.c's queue (bytes of 44.1 kHz 16-bit stereo) plus what the A2DP stack and the sink buffer */
        uint64_t frames = bt_audio_queued() / 4;
        return (uint32_t)(frames * 1000000 / BT_SAMPLE_RATE) + BT_SINK_LATENCY_MS * 1000;
    }
    if (route == ROUTE_DAC && rate) {
        /* A blocking I2S write returns once its data fits, so right after one the DMA ring is about full */
        return (uint32_t)((uint64_t)DMA_COUNT * DMA_FRAMES * 1000000 / rate);
    }
    return 0;
}
