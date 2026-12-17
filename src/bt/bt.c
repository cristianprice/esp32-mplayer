/* Bluetooth speaker (A2DP sink + AVRCP). See bt.h.
 *
 * Threads involved:
 *  - "bt_ctl" (this module): starts/stops the stack on mode changes and pushes knob volume changes to the
 *    phone. Starting and stopping block for a few hundred ms, so they never run on the UI task.
 *  - Bluedroid's BTC task: runs all the callbacks below (GAP, A2DP, AVRCP) and the decoded-audio callback.
 *    They only record state, fill the PCM buffer and post requests; nothing in them waits.
 *  - The audio task (audio.c): drains the PCM buffer into I2S once audio_play_bt() was requested.
 *
 * Pairing uses Secure Simple Pairing with "no input, no output" capability ("just works"), so a phone pairs
 * without a PIN prompt on the device (it has no keyboard to confirm one). Older phones that only know legacy
 * pairing get the fixed PIN 0000. Bonding keys are kept by Bluedroid in NVS; the last connected phone's
 * address is saved too and reconnected when Bluetooth is switched on. */
#include <stdatomic.h>
#include <string.h>
#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "nvs.h"
#include "audio.h"
#include "bt.h"
#include "power.h"
#include "settings.h"
#include "status.h"

#define SINK_BYTES      (64 * 1024)   /* decoded PCM buffer, PSRAM: ~370 ms of 44.1 kHz stereo */
#define VOLUME_POLL_MS  300           /* how often the control task checks for knob volume changes */
#define CTL_STACK       4096
#define NVS_NS          "bt"
#define NVS_PEER        "peer"        /* blob: address of the last connected phone */
#define AVRC_VOLUME_MAX 127           /* AVRCP absolute volume range is 0..127 */

static const char *TAG = "bt";

static QueueHandle_t mode_q;          /* bt_set_mode() -> control task */
static atomic_int mode;               /* bt_mode_t requested (and saved) */
static atomic_int state;              /* bt_state_t */
static bool stack_up;                 /* controller + Bluedroid + profiles running; control task only */

/* Decoded audio from the phone. Created on first start and kept (64 KB of PSRAM) so a stop/start cycle
 * never frees it while the audio task might still be reading. */
static StreamBufferHandle_t sink_buf;
static atomic_uint sink_rate = 44100;
static atomic_uint sink_channels = 2;
static atomic_bool sink_started;      /* A2DP audio state is "started" */
static atomic_uint dropped;           /* packets dropped because the buffer was full (nobody playing) */
static atomic_uint received;          /* PCM bytes decoded since the last audio start (diagnostics) */

/* Connection and track info, written from BTC callbacks and read by the UI */
static SemaphoreHandle_t info_lock;
static esp_bd_addr_t peer_bda;
static bool peer_connected;
static char peer_name[64];
static char track_title[128];
static char track_artist[96];
static atomic_bool remote_playing;

/* Scan results, written from the GAP callback and read by the UI (under info_lock) */
static bt_found_t found[BT_MAX_FOUND];
static int found_n;
static atomic_bool scanning;
static atomic_bool connect_failed;

/* AVRCP state, only touched from BTC callbacks and the control task (single words, no lock needed) */
static atomic_bool avrc_connected;    /* the phone's AVRCP target (remote control of the phone) is up */
static atomic_uint tl;                /* transaction label counter; AVRCP uses 4 bits */
static atomic_bool volume_registered; /* the phone asked to be told about volume changes */
static atomic_int volume_reported = -1;   /* last level (percent) the phone knows about */

/* ---------------------------------------------------------------- helpers */

static uint8_t next_tl(void)
{
    return atomic_fetch_add(&tl, 1) & 0x0F;
}

static uint8_t percent_to_avrc(int pct)
{
    return (uint8_t)((pct * AVRC_VOLUME_MAX + 50) / 100);
}

static int avrc_to_percent(uint8_t v)
{
    return (v * 100 + AVRC_VOLUME_MAX / 2) / AVRC_VOLUME_MAX;
}

/* Copies an AVRCP attribute (not NUL terminated) into a C string, cutting it to fit */
static void copy_attr(char *dst, size_t n, const uint8_t *text, int len)
{
    if (len < 0) len = 0;
    if ((size_t)len >= n) len = n - 1;
    memcpy(dst, text, len);
    dst[len] = '\0';
}

static void clear_track_info(void)
{
    xSemaphoreTake(info_lock, portMAX_DELAY);
    track_title[0] = track_artist[0] = '\0';
    xSemaphoreGive(info_lock);
    atomic_store(&remote_playing, false);
}

/* Remembers the phone so it can be reconnected next time Bluetooth is switched on */
static void save_peer(const esp_bd_addr_t bda)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, NVS_PEER, bda, sizeof(esp_bd_addr_t));
    nvs_commit(h);
    nvs_close(h);
}

static bool load_peer(esp_bd_addr_t bda)
{
    nvs_handle_t h;
    size_t len = sizeof(esp_bd_addr_t);
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    bool ok = nvs_get_blob(h, NVS_PEER, bda, &len) == ESP_OK && len == sizeof(esp_bd_addr_t);
    nvs_close(h);
    return ok;
}

/* Discoverable and connectable while waiting for a phone. Once one is connected the device hides and refuses
 * further connections (one phone at a time); a disconnect makes it visible again. */
static void set_visible(bool visible)
{
    esp_err_t err = visible ? esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE)
                            : esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
    if (err != ESP_OK) ESP_LOGW(TAG, "set scan mode: %s", esp_err_to_name(err));
    else ESP_LOGI(TAG, "%s", visible ? "discoverable" : "hidden");
}

/* ---------------------------------------------------------------- GAP: pairing, names */

/* Phones and computers can stream to a speaker; headphones, speakers, watches etc. are left out of the list */
static bool is_audio_source(uint32_t cod)
{
    uint32_t major = esp_bt_gap_get_cod_major_dev(cod);
    return major == ESP_BT_COD_MAJOR_DEV_PHONE || major == ESP_BT_COD_MAJOR_DEV_COMPUTER;
}

/* One inquiry result. Bluedroid reports each device during the inquiry (class, RSSI, often the name in the
 * extended inquiry response) and again later with just the name for devices that did not include it. */
static void discovery_result(const struct disc_res_param *res)
{
    char name[sizeof(found[0].name)] = "";
    bool have_cod = false;
    uint32_t cod = 0;
    int rssi = 0;
    for (int i = 0; i < res->num_prop; i++) {
        const esp_bt_gap_dev_prop_t *p = &res->prop[i];
        switch (p->type) {
        case ESP_BT_GAP_DEV_PROP_BDNAME: {
            int len = p->len < (int)sizeof(name) - 1 ? p->len : (int)sizeof(name) - 1;
            memcpy(name, p->val, len);
            name[len] = '\0';
            break;
        }
        case ESP_BT_GAP_DEV_PROP_COD:
            cod = *(uint32_t *)p->val;
            have_cod = true;
            break;
        case ESP_BT_GAP_DEV_PROP_RSSI:
            rssi = *(int8_t *)p->val;
            break;
        case ESP_BT_GAP_DEV_PROP_EIR:
            if (!name[0]) {
                uint8_t len = 0;
                uint8_t *n = esp_bt_gap_resolve_eir_data(p->val, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &len);
                if (!n) n = esp_bt_gap_resolve_eir_data(p->val, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &len);
                if (n) {
                    if (len >= sizeof(name)) len = sizeof(name) - 1;
                    memcpy(name, n, len);
                    name[len] = '\0';
                }
            }
            break;
        default:
            break;
        }
    }

    ESP_LOGD(TAG, "inquiry result %02x:%02x:%02x:%02x:%02x:%02x class 0x%06lx rssi %d name \"%s\"", res->bda[0],
             res->bda[1], res->bda[2], res->bda[3], res->bda[4], res->bda[5], (unsigned long)cod, rssi, name);
    xSemaphoreTake(info_lock, portMAX_DELAY);
    int i = 0;
    while (i < found_n && memcmp(found[i].bda, res->bda, sizeof(esp_bd_addr_t))) i++;
    if (i == found_n) {
        /* New device: only phones/computers, and only if there is room */
        if (!have_cod || !is_audio_source(cod) || found_n == BT_MAX_FOUND) {
            xSemaphoreGive(info_lock);
            return;
        }
        memset(&found[i], 0, sizeof(found[i]));
        memcpy(found[i].bda, res->bda, sizeof(esp_bd_addr_t));
        found_n++;
    }
    if (name[0]) strlcpy(found[i].name, name, sizeof(found[i].name));
    if (rssi) found[i].rssi = rssi;
    xSemaphoreGive(info_lock);
    if (name[0]) ESP_LOGI(TAG, "found %s (%d dBm)", name, rssi);
}

static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT:
        discovery_result(&param->disc_res);
        break;
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
        /* "Stopped" comes after the inquiry and the name lookups that follow it */
        atomic_store(&scanning, param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STARTED);
        ESP_LOGI(TAG, "scan %s", atomic_load(&scanning) ? "started" : "finished");
        break;
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) ESP_LOGI(TAG, "paired with %s", param->auth_cmpl.device_name);
        else ESP_LOGW(TAG, "pairing failed: %d", param->auth_cmpl.stat);
        break;
    case ESP_BT_GAP_CFM_REQ_EVT:
        /* Numeric comparison: the device has no way to show/confirm the number, accept it */
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;
    case ESP_BT_GAP_READ_REMOTE_NAME_EVT:
        if (param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
            xSemaphoreTake(info_lock, portMAX_DELAY);
            strlcpy(peer_name, (const char *)param->read_rmt_name.rmt_name, sizeof(peer_name));
            xSemaphoreGive(info_lock);
            ESP_LOGI(TAG, "peer name: %s", peer_name);
        }
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------- A2DP sink */

/* Decoded PCM from Bluedroid's SBC decoder, 16-bit interleaved. Whole packets only: a partial write would
 * leave half a frame in the buffer and swap the channels (or worse) from then on. */
static void sink_data_cb(const uint8_t *data, uint32_t len)
{
    atomic_fetch_add(&received, len);
    if (xStreamBufferSpacesAvailable(sink_buf) >= len) xStreamBufferSend(sink_buf, data, len, 0);
    else atomic_fetch_add(&dropped, 1);
}

/* Sample rate and channel count from the negotiated SBC configuration */
static void sink_configured(const esp_a2d_mcc_t *mcc)
{
    if (mcc->type != ESP_A2D_MCT_SBC) return;
    unsigned rate = 16000;
    uint8_t sf = mcc->cie.sbc_info.samp_freq;
    if (sf & ESP_A2D_SBC_CIE_SF_32K) rate = 32000;
    else if (sf & ESP_A2D_SBC_CIE_SF_44K) rate = 44100;
    else if (sf & ESP_A2D_SBC_CIE_SF_48K) rate = 48000;
    atomic_store(&sink_rate, rate);
    atomic_store(&sink_channels, (mcc->cie.sbc_info.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_MONO) ? 1 : 2);
    ESP_LOGI(TAG, "audio format: %u Hz, %u channel(s)", rate, (unsigned)atomic_load(&sink_channels));
}

static void a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT: {
        esp_a2d_connection_state_t cs = param->conn_stat.state;
        if (cs == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            xSemaphoreTake(info_lock, portMAX_DELAY);
            memcpy(peer_bda, param->conn_stat.remote_bda, sizeof(peer_bda));
            peer_connected = true;
            peer_name[0] = '\0';
            xSemaphoreGive(info_lock);
            save_peer(param->conn_stat.remote_bda);
            esp_bt_gap_read_remote_name(param->conn_stat.remote_bda);
            set_visible(false);
            atomic_store(&connect_failed, false);
            atomic_store(&state, BT_STATE_CONNECTED);
            status_set_bluetooth(true);
            ESP_LOGI(TAG, "phone connected");
        } else if (cs == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            xSemaphoreTake(info_lock, portMAX_DELAY);
            peer_connected = false;
            peer_name[0] = '\0';
            xSemaphoreGive(info_lock);
            atomic_store(&sink_started, false);
            clear_track_info();
            status_set_bluetooth(false);
            /* A disconnect while connecting means bt_connect() failed (phone out of range, pairing refused) */
            if (atomic_load(&state) == BT_STATE_CONNECTING) atomic_store(&connect_failed, true);
            /* Back to waiting for a phone, unless the stack is being shut down */
            if (atomic_load(&mode) == BT_MODE_SPEAKER && atomic_load(&state) != BT_STATE_STARTING) {
                set_visible(true);
                atomic_store(&state, BT_STATE_WAITING);
            }
            ESP_LOGI(TAG, "phone disconnected");
        }
        break;
    }
    case ESP_A2D_AUDIO_STATE_EVT:
        if (param->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED) {
            /* The phone pressed play: take over the DAC (stops local music, like plugging in a source) */
            atomic_store(&sink_started, true);
            atomic_store(&state, BT_STATE_STREAMING);
            audio_play_bt();
        } else {
            /* Suspended: the audio task drains what is left and goes idle on its own */
            atomic_store(&sink_started, false);
            if (atomic_load(&state) == BT_STATE_STREAMING) atomic_store(&state, BT_STATE_CONNECTED);
        }
        ESP_LOGI(TAG, "audio %s (received %u bytes, dropped %u packets)",
                 atomic_load(&sink_started) ? "started" : "suspended", atomic_exchange(&received, 0),
                 atomic_exchange(&dropped, 0));
        break;
    case ESP_A2D_AUDIO_CFG_EVT:
        sink_configured(&param->audio_cfg.mcc);
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------- AVRCP controller: the phone as target */

/* Asks the phone for the current track's title and artist */
static void request_metadata(void)
{
    esp_avrc_ct_send_metadata_cmd(next_tl(), ESP_AVRC_MD_ATTR_TITLE | ESP_AVRC_MD_ATTR_ARTIST);
}

/* Registers for one notification; AVRCP notifications are one-shot and must be renewed after each change */
static void register_notification(uint8_t event_id)
{
    esp_avrc_ct_send_register_notification_cmd(next_tl(), event_id, 0);
}

static void avrc_ct_cb(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param)
{
    switch (event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT:
        atomic_store(&avrc_connected, param->conn_stat.connected);
        if (param->conn_stat.connected) esp_avrc_ct_send_get_rn_capabilities_cmd(next_tl());
        else clear_track_info();
        break;
    case ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT: {
        /* Subscribe to what the phone supports: track changes (for the title) and play/pause state */
        esp_avrc_rn_evt_cap_mask_t caps = param->get_rn_caps_rsp.evt_set;
        if (esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_TEST, &caps, ESP_AVRC_RN_TRACK_CHANGE))
            register_notification(ESP_AVRC_RN_TRACK_CHANGE);
        if (esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_TEST, &caps, ESP_AVRC_RN_PLAY_STATUS_CHANGE))
            register_notification(ESP_AVRC_RN_PLAY_STATUS_CHANGE);
        request_metadata();
        break;
    }
    case ESP_AVRC_CT_METADATA_RSP_EVT:
        xSemaphoreTake(info_lock, portMAX_DELAY);
        if (param->meta_rsp.attr_id == ESP_AVRC_MD_ATTR_TITLE)
            copy_attr(track_title, sizeof(track_title), param->meta_rsp.attr_text, param->meta_rsp.attr_length);
        else if (param->meta_rsp.attr_id == ESP_AVRC_MD_ATTR_ARTIST)
            copy_attr(track_artist, sizeof(track_artist), param->meta_rsp.attr_text, param->meta_rsp.attr_length);
        xSemaphoreGive(info_lock);
        break;
    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
        if (param->change_ntf.event_id == ESP_AVRC_RN_TRACK_CHANGE) {
            request_metadata();
            register_notification(ESP_AVRC_RN_TRACK_CHANGE);
        } else if (param->change_ntf.event_id == ESP_AVRC_RN_PLAY_STATUS_CHANGE) {
            atomic_store(&remote_playing, param->change_ntf.event_parameter.playback == ESP_AVRC_PLAYBACK_PLAYING);
            register_notification(ESP_AVRC_RN_PLAY_STATUS_CHANGE);
        }
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------- AVRCP target: absolute volume */

/* The phone controls our volume (its slider sets the level here instead of scaling the audio) and, after
 * registering, is told when the knob changes it */
static void avrc_tg_cb(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param)
{
    switch (event) {
    case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT: {
        int pct = avrc_to_percent(param->set_abs_vol.volume);
        audio_set_volume(pct);
        atomic_store(&volume_reported, pct);   /* the phone already knows this level */
        ESP_LOGI(TAG, "phone set volume %d%%", pct);
        break;
    }
    case ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT:
        if (param->reg_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
            int pct = audio_volume();
            esp_avrc_rn_param_t rn = {.volume = percent_to_avrc(pct)};
            esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_INTERIM, &rn);
            atomic_store(&volume_reported, pct);
            atomic_store(&volume_registered, true);
        }
        break;
    default:
        break;
    }
}

/* Called periodically by the control task: tells the phone about volume changes made with the knob */
static void sync_volume(void)
{
    if (!atomic_load(&volume_registered)) return;
    int pct = audio_volume();
    if (pct == atomic_load(&volume_reported)) return;
    esp_avrc_rn_param_t rn = {.volume = percent_to_avrc(pct)};
    /* A "changed" response completes the registration; the phone registers again to hear the next one */
    atomic_store(&volume_registered, false);
    atomic_store(&volume_reported, pct);
    esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_CHANGED, &rn);
}

/* ---------------------------------------------------------------- stack start / stop */

/* Shuts down whatever part of the stack is running, in reverse order of start_stack() */
static void stop_stack(void)
{
    atomic_store(&state, BT_STATE_STARTING);   /* "busy": keeps the disconnect handler from going visible */
    if (audio_is_bt()) audio_stop();
    atomic_store(&sink_started, false);

    if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED) {
        xSemaphoreTake(info_lock, portMAX_DELAY);
        bool connected = peer_connected;
        esp_bd_addr_t bda;
        memcpy(bda, peer_bda, sizeof(bda));
        xSemaphoreGive(info_lock);
        if (connected) {
            /* Polite disconnect so the phone does not wait for a link timeout */
            esp_a2d_sink_disconnect(bda);
            for (int i = 0; i < 20 && peer_connected; i++) vTaskDelay(pdMS_TO_TICKS(50));
        }
        /* AVRCP first: Bluedroid wants it gone before A2DP */
        esp_avrc_ct_deinit();
        esp_avrc_tg_deinit();
        esp_a2d_sink_deinit();
        vTaskDelay(pdMS_TO_TICKS(200));   /* profile deinit completes asynchronously in the BTC task */
        esp_bluedroid_disable();
    }
    if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_INITIALIZED) esp_bluedroid_deinit();
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED) esp_bt_controller_disable();
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_INITED) esp_bt_controller_deinit();

    atomic_store(&avrc_connected, false);
    atomic_store(&volume_registered, false);
    atomic_store(&scanning, false);
    clear_track_info();
    stack_up = false;
    status_set_bluetooth(false);   /* in case the disconnect event never came */
    power_activity(POWER_ACT_BT, false);
    atomic_store(&state, BT_STATE_OFF);
    ESP_LOGI(TAG, "stopped");
}

#define CHECK(call)                                                          \
    do {                                                                     \
        esp_err_t err_ = (call);                                             \
        if (err_ != ESP_OK) {                                                \
            ESP_LOGE(TAG, "%s: %s", #call, esp_err_to_name(err_));          \
            goto fail;                                                       \
        }                                                                    \
    } while (0)

static void start_stack(void)
{
    atomic_store(&state, BT_STATE_STARTING);
    /* Classic Bluetooth cannot run through light sleep (controller sleep is not enabled), keep the chip up */
    power_activity(POWER_ACT_BT, true);
    if (!sink_buf) sink_buf = xStreamBufferCreateWithCaps(SINK_BYTES, 1, MALLOC_CAP_SPIRAM);
    if (!sink_buf) goto fail;
    xStreamBufferReset(sink_buf);

    esp_bt_controller_config_t ctrl = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    CHECK(esp_bt_controller_init(&ctrl));
    CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));
    esp_bluedroid_config_t host = BT_BLUEDROID_INIT_CONFIG_DEFAULT();   /* SSP on */
    CHECK(esp_bluedroid_init_with_cfg(&host));
    CHECK(esp_bluedroid_enable());

    CHECK(esp_bt_gap_register_callback(gap_cb));
    CHECK(esp_bt_gap_set_device_name(BT_DEVICE_NAME));
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;   /* "just works" pairing */
    CHECK(esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(iocap)));
    esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
    CHECK(esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_FIXED, 4, pin));

    /* AVRCP before A2DP, as Bluedroid expects. TG advertises absolute volume support. */
    CHECK(esp_avrc_ct_register_callback(avrc_ct_cb));
    CHECK(esp_avrc_ct_init());
    CHECK(esp_avrc_tg_register_callback(avrc_tg_cb));
    CHECK(esp_avrc_tg_init());
    esp_avrc_rn_evt_cap_mask_t events = {0};
    esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &events, ESP_AVRC_RN_VOLUME_CHANGE);
    CHECK(esp_avrc_tg_set_rn_evt_cap(&events));

    CHECK(esp_a2d_register_callback(a2d_cb));
    CHECK(esp_a2d_sink_register_data_callback(sink_data_cb));
    CHECK(esp_a2d_sink_init());

    /* Show up as a loudspeaker in the phone's device list */
    esp_bt_cod_t cod = {
        .major = ESP_BT_COD_MAJOR_DEV_AV,
        .minor = 0x05,   /* Audio/Video minor class: loudspeaker */
        .service = ESP_BT_COD_SRVC_RENDERING | ESP_BT_COD_SRVC_AUDIO,   /* values are relative to the field */
    };
    esp_bt_gap_set_cod(cod, ESP_BT_INIT_COD);

    stack_up = true;
    atomic_store(&state, BT_STATE_WAITING);
    set_visible(true);
    ESP_LOGI(TAG, "speaker ready as \"%s\"", BT_DEVICE_NAME);

    /* Try the last phone; if it is away or has Bluetooth off this just fails and we stay discoverable */
    esp_bd_addr_t last;
    if (load_peer(last)) esp_a2d_sink_connect(last);
    return;

fail:
    stop_stack();
    atomic_store(&state, BT_STATE_FAILED);
}

/* Control task: applies mode changes and keeps the phone's volume display in sync */
static void ctl_task(void *arg)
{
    for (;;) {
        bt_mode_t want;
        if (xQueueReceive(mode_q, &want, pdMS_TO_TICKS(VOLUME_POLL_MS)) == pdTRUE) {
            if (stack_up) stop_stack();
            if (want != BT_MODE_OFF) start_stack();
        }
        if (stack_up) sync_volume();
    }
}

/* ---------------------------------------------------------------- public API */

void bt_scan(void)
{
    if (!stack_up || atomic_load(&state) != BT_STATE_WAITING || atomic_load(&scanning)) return;
    xSemaphoreTake(info_lock, portMAX_DELAY);
    found_n = 0;
    xSemaphoreGive(info_lock);
    atomic_store(&connect_failed, false);
    /* General inquiry for 8 x 1.28 s (~10 s), any number of responses */
    esp_err_t err = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 8, 0);
    if (err == ESP_OK) atomic_store(&scanning, true);   /* immediate feedback; the GAP event confirms */
    else ESP_LOGW(TAG, "scan: %s", esp_err_to_name(err));
}

bool bt_scanning(void)
{
    return atomic_load(&scanning);
}

int bt_found(bt_found_t *out, int max)
{
    if (!info_lock) return 0;
    xSemaphoreTake(info_lock, portMAX_DELAY);
    int n = found_n < max ? found_n : max;
    memcpy(out, found, n * sizeof(*out));
    xSemaphoreGive(info_lock);
    return n;
}

void bt_connect(const uint8_t bda[6])
{
    if (!stack_up || atomic_load(&state) != BT_STATE_WAITING) return;
    if (atomic_load(&scanning)) esp_bt_gap_cancel_discovery();   /* inquiry and paging don't mix well */
    atomic_store(&connect_failed, false);
    atomic_store(&state, BT_STATE_CONNECTING);
    esp_bd_addr_t addr;
    memcpy(addr, bda, sizeof(addr));
    if (esp_a2d_sink_connect(addr) != ESP_OK) {
        atomic_store(&connect_failed, true);
        atomic_store(&state, BT_STATE_WAITING);
    }
}

bool bt_connect_failed(void)
{
    return atomic_load(&connect_failed);
}

esp_err_t bt_init(void)
{
    info_lock = xSemaphoreCreateMutex();
    mode_q = xQueueCreate(2, sizeof(bt_mode_t));
    if (!info_lock || !mode_q || xTaskCreatePinnedToCore(ctl_task, "bt_ctl", CTL_STACK, NULL, 4, NULL, 0) != pdPASS)
        return ESP_ERR_NO_MEM;
    bt_mode_t saved = settings_get()->bt_mode == BT_MODE_SPEAKER ? BT_MODE_SPEAKER : BT_MODE_OFF;
    /* Safety net: if the last reset was a crash, don't bring Bluetooth up automatically. Otherwise a fault in
     * the stack start-up would reboot the device in a loop with no way to reach the off switch. */
    esp_reset_reason_t why = esp_reset_reason();
    if (saved != BT_MODE_OFF && (why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT)) {
        ESP_LOGW(TAG, "last reset was a crash (%d): not starting Bluetooth automatically", why);
        saved = BT_MODE_OFF;
        settings_set_bt_mode(saved);
    }
    atomic_store(&mode, saved);
    if (saved != BT_MODE_OFF) xQueueSend(mode_q, &saved, 0);
    return ESP_OK;
}

void bt_set_mode(bt_mode_t m)
{
    if (!mode_q || m == atomic_load(&mode)) return;
    atomic_store(&mode, m);
    settings_set_bt_mode(m);
    atomic_store(&state, BT_STATE_STARTING);   /* immediate feedback; the task sets the real state */
    /* Only the latest wish matters: replace anything still queued */
    xQueueReset(mode_q);
    xQueueSend(mode_q, &m, 0);
}

bt_mode_t bt_mode(void)
{
    return atomic_load(&mode);
}

bt_state_t bt_state(void)
{
    return atomic_load(&state);
}

void bt_peer_name(char *out, size_t n)
{
    if (!info_lock) {
        out[0] = '\0';
        return;
    }
    xSemaphoreTake(info_lock, portMAX_DELAY);
    strlcpy(out, peer_connected ? peer_name : "", n);
    xSemaphoreGive(info_lock);
}

void bt_track_info(char *title, size_t title_n, char *artist, size_t artist_n)
{
    if (!info_lock) {
        title[0] = artist[0] = '\0';
        return;
    }
    xSemaphoreTake(info_lock, portMAX_DELAY);
    strlcpy(title, track_title, title_n);
    strlcpy(artist, track_artist, artist_n);
    xSemaphoreGive(info_lock);
}

bool bt_remote_playing(void)
{
    return atomic_load(&remote_playing);
}

void bt_remote_command(bt_cmd_t cmd)
{
    static const uint8_t keys[] = {
        [BT_CMD_PLAY] = ESP_AVRC_PT_CMD_PLAY, [BT_CMD_PAUSE] = ESP_AVRC_PT_CMD_PAUSE,
        [BT_CMD_NEXT] = ESP_AVRC_PT_CMD_FORWARD, [BT_CMD_PREVIOUS] = ESP_AVRC_PT_CMD_BACKWARD,
    };
    if (!atomic_load(&avrc_connected)) return;
    /* A button press is a press followed by a release */
    esp_avrc_ct_send_passthrough_cmd(next_tl(), keys[cmd], ESP_AVRC_PT_CMD_STATE_PRESSED);
    esp_avrc_ct_send_passthrough_cmd(next_tl(), keys[cmd], ESP_AVRC_PT_CMD_STATE_RELEASED);
}

void bt_disconnect(void)
{
    if (!info_lock) return;
    xSemaphoreTake(info_lock, portMAX_DELAY);
    bool connected = peer_connected;
    esp_bd_addr_t bda;
    memcpy(bda, peer_bda, sizeof(bda));
    xSemaphoreGive(info_lock);
    if (connected) esp_a2d_sink_disconnect(bda);
}

bool bt_sink_active(void)
{
    return atomic_load(&sink_started);
}

unsigned bt_sink_rate(void)
{
    return atomic_load(&sink_rate);
}

unsigned bt_sink_channels(void)
{
    return atomic_load(&sink_channels);
}

size_t bt_sink_read(void *buf, size_t n, unsigned timeout_ms)
{
    if (!sink_buf) return 0;
    size_t frame = 2 * bt_sink_channels();
    n -= n % frame;   /* the buffer only ever holds whole frames, so whole-frame reads stay aligned */
    return xStreamBufferReceive(sink_buf, buf, n, pdMS_TO_TICKS(timeout_ms));
}

size_t bt_sink_buffered(void)
{
    return sink_buf ? xStreamBufferBytesAvailable(sink_buf) : 0;
}

size_t bt_sink_capacity(void)
{
    return SINK_BYTES;
}

void bt_sink_flush(void)
{
    if (sink_buf) xStreamBufferReset(sink_buf);
}
