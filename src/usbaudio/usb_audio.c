/*
 * USB sound card on the ESP32-S31's USB-OTG port (TinyUSB, UAC2). See usb_audio.h for the behaviour and
 * usb_desc.h for the USB topology.
 *
 * Tasks and data flow:
 *  - TinyUSB task ("usb", core 0, priority 5, 6 KB stack in PSRAM; it never touches flash or NVS): brings up
 *    the UTMI PHY and the device stack, handles the control requests (sample rate, volume, mute, stream
 *    start/stop) in TinyUSB's callbacks below, connects/disconnects on request and, every POLL_MS, reports a
 *    device-side volume change to the PC and sends queued media keys (usb_media_keys.c). All volume state is
 *    owned by this task, so it needs no lock.
 *  - USB interrupt: tud_audio_rx_done_isr() moves each received packet (125 us of audio at high speed) from
 *    TinyUSB's small internal FIFO into the PSRAM drift FIFO, without waking any task.
 *  - Audio task (audio.c, play_usb()): usb_audio_consume(), usb_audio_read(), usb_audio_stream_alive().
 * Flags shared between them are atomics.
 *
 * Memory: drift FIFO 32 KB and task stack in PSRAM, both allocated the first time USB audio is enabled (never
 * freed: switching off only disconnects). TinyUSB's state and endpoint buffers are static internal RAM (about
 * 2.8 KB with this module's own statics, DMA-capable where needed; see tusb_config.h), present even while off.
 */
#include <stdatomic.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_private/usb_phy.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tusb.h"
#include "audio.h"
#include "settings.h"
#include "uac_core.h"
#include "usb_audio.h"
#include "usb_desc.h"
#include "usb_media_keys.h"

/* Drift FIFO: 8192 frames = 170 ms at 48 kHz. The controller keeps about 40 ms queued; playback starts at
 * 40 ms + one DAC DMA ring (output.c: 6 x 240 frames), since the first writes fill that ring at once. 0.2 % is
 * the largest rate correction: far more than real clock drift (< 0.03 %), and inaudible (3.5 cents). */
#define FIFO_FRAMES     8192
#define FIFO_TARGET     1920
#define FIFO_PREFILL    (FIFO_TARGET + 6 * 240)
#define FIFO_MAX_PPM    2000

#define TASK_STACK      6144        /* TinyUSB + logging + audio_play_usb() request (path buffer) */
#define POLL_MS         50          /* volume sync / connect requests are handled at least this often */
#define SILENT_US       1000000     /* no packet for this long: the stream is considered stopped */

static const char *TAG = "usb_audio";

static const uint32_t rates[] = {44100, 48000};   /* sample rates offered to the host */

static TaskHandle_t task;
static esp_pm_lock_handle_t no_sleep;   /* held while enabled: light sleep would drop the device off the bus */
static uac_fifo_t fifo;

static atomic_bool enabled;          /* Settings switch */
static atomic_bool want_connected;   /* UI -> TinyUSB task: pull-up on (true) or off */
static atomic_bool mounted;          /* configured by a host */
static atomic_bool suspended;        /* bus suspended: PC asleep, or the cable was pulled (no VBUS sensing) */
static atomic_bool streaming;        /* the host selected the streaming alternate setting */
static atomic_bool consuming;        /* the audio task reads the FIFO: the interrupt fills it */
static atomic_bool muted;
static atomic_uint rate = 48000;
static atomic_uint packets;          /* packets received, for the stream watchdog */

/* Volume as seen by the host (TinyUSB task only) */
static int16_t volume_db256;          /* value returned for GET CUR, 1/256 dB */
static int synced_percent = -1;       /* player volume that volume_db256 stands for */
static bool notify_pending;           /* a change still has to be reported over the interrupt endpoint */

/* Stream watchdog (audio task only) */
static unsigned seen_packets;
static int64_t seen_at;

/* ---------------------------------------------------------------- volume */

/* Picks up a volume change made on the device (knob, headphones). True if there was one. */
static bool sync_from_player(void)
{
    int p = audio_volume();
    if (p == synced_percent) return false;
    synced_percent = p;
    volume_db256 = (int16_t)uac_percent_to_db256(p);
    return true;
}

/* Tells the host that the master volume changed (UAC2 6.1 interrupt message); it then reads the new value
 * with GET CUR. Hosts that ignore the message simply keep their own slider position. */
static void notify_host(void)
{
    const audio_interrupt_data_t msg = {.v2 = {
        .bInfo = 0,                                 /* class-specific, from an interface */
        .bAttribute = AUDIO20_CS_REQ_CUR,           /* the current value changed */
        .wValue_cn_or_mcn = 0,                      /* master channel */
        .wValue_cs = AUDIO20_FU_CTRL_VOLUME,
        .wIndex_ep_or_int = UAC_ITF_CONTROL,
        .wIndex_entity_id = UAC_ENTITY_FEATURE,
    }};
    notify_pending = !tud_audio_int_write(&msg);   /* busy: retry on the next poll */
}

/* ---------------------------------------------------------------- TinyUSB task */

static void usb_task(void *arg)
{
    /* The S31's OTG controller only has the UTMI (high-speed) PHY, on dedicated pads; the USB-Serial/JTAG
     * port has its own PHY on GPIO33/34, so flashing over the other cable orientation is unaffected.
     * Bus powered from the PC's point of view: no VBUS sensing pin is wired. */
    const usb_phy_config_t phy_cfg = {
        .controller = USB_PHY_CTRL_OTG,
        .target = USB_PHY_TARGET_UTMI,
        .otg_mode = USB_OTG_MODE_DEVICE,
        .otg_speed = USB_PHY_SPEED_HIGH,
    };
    usb_phy_handle_t phy = NULL;
    esp_err_t err = usb_new_phy(&phy_cfg, &phy);
    const tusb_rhport_init_t init = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_HIGH};
    if (err != ESP_OK || !tusb_rhport_init(0, &init)) {
        ESP_LOGE(TAG, "USB device start failed (PHY: %s)", esp_err_to_name(err));
        if (phy) usb_del_phy(phy);
        for (;;) vTaskDelay(portMAX_DELAY);   /* a WithCaps task cannot delete itself; just stay parked */
    }
    ESP_LOGI(TAG, "USB audio device started");

    bool connected = true;   /* the stack attaches (pull-up on) when it starts */
    for (;;) {
        tud_task_ext(POLL_MS, false);
        bool want = atomic_load(&want_connected);
        if (want != connected) {
            if (want) {
                tud_connect();
            } else {
                tud_disconnect();
                /* Without VBUS sensing no unmount callback follows: forget the host here */
                atomic_store(&mounted, false);
                atomic_store(&streaming, false);
            }
            connected = want;
            ESP_LOGI(TAG, "%s", want ? "Connected to USB" : "Disconnected from USB");
        }
        if (atomic_load(&mounted) && (sync_from_player() || notify_pending)) notify_host();
        usb_media_keys_poll();
    }
}

/* ---------------------------------------------------------------- TinyUSB device callbacks */

void tud_mount_cb(void)
{
    atomic_store(&suspended, false);
    atomic_store(&mounted, true);
    ESP_LOGI(TAG, "Configured by the PC (%s speed)", tud_speed_get() == TUSB_SPEED_HIGH ? "high" : "full");
}

void tud_umount_cb(void)
{
    atomic_store(&mounted, false);
    atomic_store(&streaming, false);
}

void tud_suspend_cb(bool remote_wakeup_en)
{
    (void)remote_wakeup_en;
    atomic_store(&suspended, true);
    atomic_store(&streaming, false);
}

void tud_resume_cb(void)
{
    atomic_store(&suspended, false);
}

/* ---------------------------------------------------------------- audio class callbacks */

/* The streaming interface switched between alt 0 (idle) and alt 1 (PCM). Only an idle -> streaming change
 * takes over the player, so a local track started while the PC keeps its stream open is not interrupted
 * again until the PC starts a new stream. */
static void set_streaming(bool on)
{
    bool was = atomic_exchange(&streaming, on);
    if (on && !was) {
        ESP_LOGI(TAG, "PC started streaming, %u Hz", atomic_load(&rate));
        audio_play_usb();
    } else if (!on && was) {
        ESP_LOGI(TAG, "PC stopped streaming");
    }
}

bool tud_audio_set_itf_cb(uint8_t rhport, tusb_control_request_t const *request)
{
    (void)rhport;
    if (tu_u16_low(request->wIndex) == UAC_ITF_STREAMING) set_streaming(tu_u16_low(request->wValue) != 0);
    return true;
}

bool tud_audio_set_itf_close_ep_cb(uint8_t rhport, tusb_control_request_t const *request)
{
    (void)rhport;
    if (tu_u16_low(request->wIndex) == UAC_ITF_STREAMING && tu_u16_low(request->wValue) == 0) set_streaming(false);
    return true;
}

/* Runs in the USB interrupt after each received packet. Always drains TinyUSB's FIFO; the samples are kept
 * only while the audio task is playing the USB source. */
bool tud_audio_rx_done_isr(uint8_t rhport, uint16_t n_bytes_received, uint8_t func_id, uint8_t ep_out,
                           uint8_t cur_alt_setting)
{
    (void)rhport;
    (void)n_bytes_received;
    (void)func_id;
    (void)ep_out;
    (void)cur_alt_setting;
    static int16_t packet[CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX / sizeof(int16_t)];
    uint16_t n;
    while ((n = tud_audio_read(packet, sizeof(packet))) > 0) {
        if (atomic_load_explicit(&consuming, memory_order_relaxed)) uac_fifo_write(&fifo, packet, n / 4);
    }
    atomic_fetch_add_explicit(&packets, 1, memory_order_relaxed);
    return true;
}

/* GET requests to the clock (rate, rate list, validity) and the feature unit (mute, volume, volume range).
 * Anything else is stalled, which tells the host the control does not exist. */
bool tud_audio_get_req_entity_cb(uint8_t rhport, tusb_control_request_t const *request)
{
    const uint8_t entity = TU_U16_HIGH(request->wIndex);
    const uint8_t selector = TU_U16_HIGH(request->wValue);
    const uint8_t channel = TU_U16_LOW(request->wValue);
    const tusb_control_request_t *r = request;

    if (entity == UAC_ENTITY_CLOCK && selector == AUDIO20_CS_CTRL_SAM_FREQ) {
        if (r->bRequest == AUDIO20_CS_REQ_CUR) {
            audio20_control_cur_4_t cur = {.bCur = (int32_t)tu_htole32(atomic_load(&rate))};
            return tud_audio_buffer_and_schedule_control_xfer(rhport, r, &cur, sizeof(cur));
        }
        if (r->bRequest == AUDIO20_CS_REQ_RANGE) {
            audio20_control_range_4_n_t(2) range = {.wNumSubRanges = tu_htole16(2)};
            for (int i = 0; i < 2; i++) {
                range.subrange[i].bMin = (int32_t)rates[i];
                range.subrange[i].bMax = (int32_t)rates[i];
                range.subrange[i].bRes = 0;
            }
            return tud_audio_buffer_and_schedule_control_xfer(rhport, r, &range, sizeof(range));
        }
    } else if (entity == UAC_ENTITY_CLOCK && selector == AUDIO20_CS_CTRL_CLK_VALID && r->bRequest == AUDIO20_CS_REQ_CUR) {
        audio20_control_cur_1_t valid = {.bCur = 1};
        return tud_audio_buffer_and_schedule_control_xfer(rhport, r, &valid, sizeof(valid));
    } else if (entity == UAC_ENTITY_FEATURE && channel == 0) {
        if (selector == AUDIO20_FU_CTRL_MUTE && r->bRequest == AUDIO20_CS_REQ_CUR) {
            audio20_control_cur_1_t cur = {.bCur = atomic_load(&muted)};
            return tud_audio_buffer_and_schedule_control_xfer(rhport, r, &cur, sizeof(cur));
        }
        if (selector == AUDIO20_FU_CTRL_VOLUME && r->bRequest == AUDIO20_CS_REQ_CUR) {
            sync_from_player();   /* report the device's current level, including knob changes */
            notify_pending = false;
            audio20_control_cur_2_t cur = {.bCur = (int16_t)tu_htole16(volume_db256)};
            return tud_audio_buffer_and_schedule_control_xfer(rhport, r, &cur, sizeof(cur));
        }
        if (selector == AUDIO20_FU_CTRL_VOLUME && r->bRequest == AUDIO20_CS_REQ_RANGE) {
            audio20_control_range_2_n_t(1) range = {
                .wNumSubRanges = tu_htole16(1),
                .subrange[0] = {.bMin = UAC_VOL_MIN_DB256, .bMax = UAC_VOL_MAX_DB256, .bRes = UAC_VOL_RES_DB256},
            };
            return tud_audio_buffer_and_schedule_control_xfer(rhport, r, &range, sizeof(range));
        }
    }
    return false;
}

/* SET CUR requests: sample rate, mute, volume */
bool tud_audio_set_req_entity_cb(uint8_t rhport, tusb_control_request_t const *request, uint8_t *buf)
{
    (void)rhport;
    const uint8_t entity = TU_U16_HIGH(request->wIndex);
    const uint8_t selector = TU_U16_HIGH(request->wValue);
    const uint8_t channel = TU_U16_LOW(request->wValue);
    if (request->bRequest != AUDIO20_CS_REQ_CUR) return false;

    if (entity == UAC_ENTITY_CLOCK && selector == AUDIO20_CS_CTRL_SAM_FREQ && request->wLength == 4) {
        uint32_t hz = tu_le32toh(tu_unaligned_read32(buf));
        if (hz != rates[0] && hz != rates[1]) return false;
        if (atomic_exchange(&rate, hz) != hz) ESP_LOGI(TAG, "PC set %u Hz", (unsigned)hz);
        return true;
    }
    if (entity == UAC_ENTITY_FEATURE && channel == 0) {
        if (selector == AUDIO20_FU_CTRL_MUTE && request->wLength == 1) {
            atomic_store(&muted, buf[0] != 0);
            return true;
        }
        if (selector == AUDIO20_FU_CTRL_VOLUME && request->wLength == 2) {
            int v = (int16_t)tu_le16toh(tu_unaligned_read16(buf));
            v = v < UAC_VOL_MIN_DB256 ? UAC_VOL_MIN_DB256 : v > UAC_VOL_MAX_DB256 ? UAC_VOL_MAX_DB256 : v;
            volume_db256 = (int16_t)v;
            /* The PC's volume is the player's volume: also for local playback and the Bluetooth headphones */
            audio_set_volume(uac_db256_to_percent(v));
            synced_percent = audio_volume();   /* not a device-side change: do not echo it back */
            notify_pending = false;
            return true;
        }
    }
    return false;
}

/* ---------------------------------------------------------------- public API */

static esp_err_t apply(bool on)
{
    if (on) {
        if (!no_sleep && esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "usb_audio", &no_sleep) != ESP_OK)
            no_sleep = NULL;   /* power management disabled: nothing to block */
        if (!task) {
            int16_t *buf = heap_caps_malloc(FIFO_FRAMES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!buf) return ESP_ERR_NO_MEM;
            uac_fifo_init(&fifo, buf, FIFO_FRAMES, FIFO_TARGET, FIFO_PREFILL, FIFO_MAX_PPM);
            atomic_store(&want_connected, true);
            if (xTaskCreatePinnedToCoreWithCaps(usb_task, "usb", TASK_STACK, NULL, 5, &task, 0,
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
                heap_caps_free(buf);
                fifo.buf = NULL;
                task = NULL;
                return ESP_ERR_NO_MEM;
            }
        }
        if (!atomic_exchange(&enabled, true) && no_sleep) esp_pm_lock_acquire(no_sleep);
        atomic_store(&want_connected, true);
    } else {
        if (atomic_exchange(&enabled, false) && no_sleep) esp_pm_lock_release(no_sleep);
        atomic_store(&want_connected, false);
    }
    return ESP_OK;
}

esp_err_t usb_audio_init(void)
{
    return settings_get()->usb_audio ? apply(true) : ESP_OK;
}

esp_err_t usb_audio_set_enabled(bool on)
{
    settings_set_usb_audio(on);
    esp_err_t err = apply(on);
    if (err != ESP_OK) ESP_LOGE(TAG, "Cannot start USB audio: %s", esp_err_to_name(err));
    return err;
}

bool usb_audio_enabled(void)
{
    return atomic_load(&enabled);
}

usb_audio_status_t usb_audio_status(void)
{
    if (!atomic_load(&enabled)) return USB_AUDIO_OFF;
    if (!atomic_load(&mounted) || atomic_load(&suspended)) return USB_AUDIO_WAITING;
    return atomic_load(&streaming) ? USB_AUDIO_STREAMING : USB_AUDIO_CONNECTED;
}

unsigned usb_audio_rate(void)
{
    return atomic_load(&rate);
}

bool usb_audio_muted(void)
{
    return atomic_load(&muted);
}

void usb_audio_consume(bool on)
{
    if (on && fifo.buf) {
        atomic_store(&consuming, false);
        uac_fifo_reset(&fifo);
        seen_packets = atomic_load(&packets);
        seen_at = esp_timer_get_time();
    }
    atomic_store(&consuming, on && fifo.buf);
}

size_t usb_audio_read(int16_t *out, size_t frames)
{
    if (!fifo.buf) {
        memset(out, 0, frames * 2 * sizeof(int16_t));
        return 0;
    }
    return uac_fifo_read(&fifo, out, frames);
}

bool usb_audio_stream_alive(void)
{
    if (!atomic_load(&streaming) || !atomic_load(&mounted) || atomic_load(&suspended) || !atomic_load(&enabled))
        return false;
    unsigned n = atomic_load(&packets);
    int64_t now = esp_timer_get_time();
    if (n != seen_packets) {
        seen_packets = n;
        seen_at = now;
    }
    return now - seen_at < SILENT_US;
}
