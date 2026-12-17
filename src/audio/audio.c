#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_audio_simple_dec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mp3_dec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "audio.h"
#include "audio_art.h"
#include "pins.h"

#define READ_BYTES  (32 * 1024)
#define PCM_SAMPLES (1152 * 2)   /* one MPEG-1 Layer III stereo frame */
#define DMA_COUNT   6
#define DMA_FRAMES  240

typedef struct {
    char path[352];
    unsigned id;
} track_request_t;

static const char *TAG = "audio";
static QueueHandle_t requests;
static atomic_int state;
static atomic_int volume = 15;
static atomic_bool paused;
static atomic_uint elapsed;

bool audio_is_mp3(const char *name)
{
    const char *ext = strrchr(name, '.');
    return ext && !strcasecmp(ext, ".mp3");
}

esp_err_t audio_play(const char *path, unsigned *track_id)
{
    static unsigned serial;
    if (!requests) return ESP_ERR_INVALID_STATE;
    track_request_t request = {0};
    size_t len = strlen(path);
    if (len >= sizeof(request.path) || !audio_is_mp3(path)) return ESP_ERR_INVALID_ARG;
    memcpy(request.path, path, len + 1);
    request.id = ++serial;
    *track_id = request.id;
    atomic_store(&paused, false);
    xQueueOverwrite(requests, &request);
    return ESP_OK;
}

void audio_stop(void)
{
    if (!requests) return;
    track_request_t request = {0};
    xQueueOverwrite(requests, &request);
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

int audio_adjust_volume(int detents)
{
    if (detents > 20) detents = 20;
    if (detents < -20) detents = -20;
    int level = audio_volume() + 5 * detents;
    level = level < 0 ? 0 : level > 100 ? 100 : level;
    atomic_store(&volume, level);
    return level;
}

static bool interrupted(void)
{
    return uxQueueMessagesWaiting(requests) != 0;
}

static esp_err_t configure_output(i2s_chan_handle_t *tx, unsigned rate)
{
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_desc_num = DMA_COUNT;
    channel.dma_frame_num = DMA_FRAMES;
    channel.auto_clear_after_cb = true;
    esp_err_t err = i2s_new_channel(&channel, tx, NULL);
    if (err != ESP_OK) return err;
    const i2s_std_config_t config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = PIN_I2S_BCK,
            .ws = PIN_I2S_WS,
            .dout = PIN_I2S_DO,
            .din = I2S_GPIO_UNUSED,
        },
    };
    return i2s_channel_init_std_mode(*tx, &config);
}

static size_t stereo_with_gain(int16_t *pcm, size_t frames, unsigned channels)
{
    int gain = audio_volume();
    gain *= gain;
    for (size_t i = frames; i > 0; i--) {
        size_t j = i - 1;
        int32_t left = pcm[j * channels];
        int32_t right = channels == 1 ? left : pcm[j * channels + 1];
        pcm[j * 2] = left * gain / 10000;
        pcm[j * 2 + 1] = right * gain / 10000;
    }
    return frames * 2 * sizeof(*pcm);
}

static bool wait_while_paused(void)
{
    if (atomic_load(&paused) && !interrupted()) {
        gpio_set_level(PIN_PA_CTRL, 0);
        atomic_store(&state, AUDIO_PAUSED);
        do {
            vTaskDelay(pdMS_TO_TICKS(20));
        } while (atomic_load(&paused) && !interrupted());
    }
    return !interrupted();
}

static bool play_track(const track_request_t *request)
{
    FILE *file = fopen(request->path, "rb");
    if (!file) {
        ESP_LOGW(TAG, "Cannot open %s", request->path);
        return false;
    }
    audio_art_load(file, request->id);

    uint8_t *input = heap_caps_malloc(READ_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *pcm = heap_caps_malloc(PCM_SAMPLES * sizeof(*pcm), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    esp_audio_simple_dec_handle_t decoder = NULL;
    i2s_chan_handle_t tx = NULL;
    bool ok = false, enabled = false;
    uint64_t frames_played = 0;
    esp_audio_simple_dec_info_t info = {0};
    esp_audio_simple_dec_cfg_t decoder_cfg = {.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3};
    if (!input || !pcm || esp_audio_simple_dec_open(&decoder_cfg, &decoder) != ESP_AUDIO_ERR_OK) goto done;

    while (!interrupted()) {
        size_t count = fread(input, 1, READ_BYTES, file);
        if (count == READ_BYTES) {
            int next = fgetc(file);
            if (next != EOF && ungetc(next, file) == EOF) goto done;
        }
        if (ferror(file)) goto done;
        esp_audio_simple_dec_raw_t raw = {.buffer = input, .len = count, .eos = feof(file)};
        while (raw.len && wait_while_paused()) {
            esp_audio_simple_dec_out_t out = {.buffer = (uint8_t *)pcm, .len = PCM_SAMPLES * sizeof(*pcm)};
            esp_audio_err_t ret = esp_audio_simple_dec_process(decoder, &raw, &out);
            if (ret != ESP_AUDIO_ERR_OK || raw.consumed > raw.len || (!raw.consumed && !out.decoded_size)) {
                ESP_LOGW(TAG, "MP3 decode error: %d", ret);
                goto done;
            }
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
            if (!out.decoded_size) continue;

            if (!enabled) {
                if (esp_audio_simple_dec_get_info(decoder, &info) != ESP_AUDIO_ERR_OK ||
                    !info.sample_rate || info.bits_per_sample != 16 ||
                    (info.channel != 1 && info.channel != 2)) goto done;
                esp_err_t err = configure_output(&tx, info.sample_rate);
                if (err == ESP_OK) err = i2s_channel_enable(tx);
                if (err != ESP_OK) {
                    ESP_LOGW(TAG, "I2S start failed: %s", esp_err_to_name(err));
                    goto done;
                }
                enabled = true;
                ESP_LOGI(TAG, "Playing MP3: %u Hz, %u channel(s)", (unsigned)info.sample_rate, (unsigned)info.channel);
            }
            size_t sample_bytes = info.channel * sizeof(*pcm);
            if (out.decoded_size > out.len || out.decoded_size % sample_bytes) goto done;
            size_t frames = out.decoded_size / sample_bytes;
            size_t bytes = stereo_with_gain(pcm, frames, info.channel);
            if (interrupted()) goto done;
            gpio_set_level(PIN_PA_CTRL, 1);
            atomic_store(&state, AUDIO_PLAYING);
            if (i2s_channel_write(tx, pcm, bytes, NULL, 200) != ESP_OK) goto done;
            frames_played += frames;
            atomic_store(&elapsed, frames_played / info.sample_rate);
        }
        if (!count || raw.eos) break;
    }
    if (enabled && !interrupted()) {
        // Push a full DMA ring of silence so the final samples play before muting.
        size_t bytes = DMA_FRAMES * 2 * sizeof(*pcm);
        memset(pcm, 0, bytes);
        for (int i = 0; i < DMA_COUNT && !interrupted(); i++)
            if (i2s_channel_write(tx, pcm, bytes, NULL, 200) != ESP_OK) goto done;
        ok = true;
    }

done:
    gpio_set_level(PIN_PA_CTRL, 0);
    if (enabled) i2s_channel_disable(tx);
    if (tx) i2s_del_channel(tx);
    if (decoder) esp_audio_simple_dec_close(decoder);
    heap_caps_free(pcm);
    heap_caps_free(input);
    fclose(file);
    return ok;
}

static void audio_task(void *arg)
{
    track_request_t request;
    for (;;) {
        xQueueReceive(requests, &request, portMAX_DELAY);
        atomic_store(&elapsed, 0);
        if (!request.path[0]) {
            atomic_store(&state, AUDIO_IDLE);
            continue;
        }
        atomic_store(&state, AUDIO_LOADING);
        bool ok = play_track(&request);
        audio_art_clear();
        atomic_store(&state, interrupted() ? AUDIO_IDLE : ok ? AUDIO_FINISHED : AUDIO_ERROR);
    }
}

esp_err_t audio_init(void)
{
    const gpio_config_t mute = {.pin_bit_mask = 1ULL << PIN_PA_CTRL, .mode = GPIO_MODE_OUTPUT};
    esp_err_t err = gpio_config(&mute);
    if (err != ESP_OK) return err;
    gpio_set_level(PIN_PA_CTRL, 0);
    if (esp_mp3_dec_register() != ESP_AUDIO_ERR_OK) return ESP_FAIL;

    requests = xQueueCreate(1, sizeof(track_request_t));
    if (!requests) return ESP_ERR_NO_MEM;
    if (xTaskCreatePinnedToCore(audio_task, "audio", 12288, NULL, 6, NULL, 1) != pdPASS) {
        vQueueDelete(requests);
        requests = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
