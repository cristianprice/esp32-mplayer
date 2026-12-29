/* Bluetooth A2DP source + AVRCP: plays to headphones and speakers. See bt.h.
 *
 * Threads involved:
 *  - "bt_ctl" (this module): starts/stops the stack on mode changes, starts the A2DP stream once a sink is
 *    connected, connects to the sink picked in the UI, reconnects to the remembered one, pushes knob volume
 *    changes to the sink and logs the diagnostics. Anything that may take a while runs here, never in the UI.
 *  - Bluedroid's BTC task: runs the GAP, A2DP and AVRCP callbacks below. They only record state and react
 *    with non-blocking calls; nothing in them waits.
 *  - Bluedroid's A2DP source task: calls source_data_cb() every few ms for the PCM to encode. It must never
 *    block: it takes what the buffer holds and pads with silence.
 *  - The audio task (audio/output.c): fills the buffer with bt_audio_write().
 *
 * Pairing uses Secure Simple Pairing with "no input, no output" capability ("just works"): headphones have no
 * display either, so neither side asks for a confirmation. Devices that only know legacy pairing get the PIN
 * 0000, which nearly all headphones and speakers use. Bluedroid keeps the link keys in NVS; the address and
 * name of the last connected sink are saved under our own keys.
 *
 * Locking: the shared state is atomics, except the peer/scan details (info_lock, held only for copies) and
 * the PCM buffer. Only one writer and one reader may use a StreamBuffer, and a flush (stop, skip) must not
 * race the reader, so the writer side takes pcm_lock while the reader only tries it and plays silence if it
 * is busy, keeping the source task from ever blocking.
 *
 * Memory: the 48 KB PCM buffer lives in PSRAM, as do most Bluedroid allocations
 * (CONFIG_BT_ALLOCATION_FROM_SPIRAM_FIRST). The controller still takes about 55 KB of internal RAM while
 * the stack runs (see the "memory (...)" log lines); stopping Bluetooth returns it.
 *
 * S31 quirk: the controller needs CONFIG_BT_CTRL_SLEEP_ENABLE (sdkconfig.defaults); without it the
 * controller's sleep-retention setup asserts at init. */
#include <stdatomic.h>
#include <string.h>
#include "esp_a2dp_api.h"
#include "esp_a2dp_legacy_api.h"
#include "esp_avrc_api.h"
#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "nvs.h"
#include "audio.h"
#include "bt.h"
#include "output.h"
#include "power.h"
#include "report.h"
#include "settings.h"
#include "status.h"

/* Diagnostics: state changes and a counter line every DIAG_PERIOD_MS while connected. Set to 0 to silence. */
#ifndef BT_DIAG
#define BT_DIAG 1
#endif

#define PCM_BYTES          (48 * 1024)  /* 44.1 kHz stereo PCM queue, PSRAM: ~280 ms */
#define CTL_PERIOD_MS      100          /* control task tick */
#define CTL_STACK          4096
#define CONNECT_TIMEOUT_MS 20000        /* give up on a connect that reports nothing */
#define MEDIA_DELAY_MS     300          /* after connecting, before starting the audio stream */
#define MEDIA_RETRY_MS     1000         /* between attempts to start the stream */
#define MEDIA_TIMEOUT_MS   3000         /* no answer to a stream request */
#define DIAG_PERIOD_MS     5000
#define NVS_NS             "bt"
#define NVS_OLD_PEER       "peer"       /* speaker mode's last phone; deleted, it must not be paged */
#define NVS_SINK           "sink"       /* blob: address of the last connected sink */
#define NVS_SINK_NAME      "sink_name"  /* its name, for the UI */
#define AVRC_VOLUME_MAX    127          /* AVRCP absolute volume range is 0..127 */

/* Reconnect attempts to the remembered sink: delay before attempt n (the last value repeats). Paging takes
 * radio time from Wi-Fi, so the attempts thin out when the sink stays away. */
static const int reconnect_delay_ms[] = {1000, 5000, 10000, 10000, 30000, 60000};

static const char *TAG = "bt";

static QueueHandle_t mode_q;          /* bt_set_mode() -> control task */
static atomic_int mode;               /* bt_mode_t requested (and saved) */
static atomic_int state;              /* bt_state_t */
static bool stack_up;                 /* controller + Bluedroid + profiles running; control task only */

/* PCM queue: audio task -> A2DP source task. Created on first start and kept (PSRAM), so a stop/start cycle
 * never frees it while the audio task might still be writing. pcm_lock only keeps a flush from resetting the
 * buffer in the middle of a read; the reader only tries it and plays silence if it is taken. */
static StreamBufferHandle_t pcm_buf;
static SemaphoreHandle_t pcm_lock;
static atomic_bool hold;              /* paused: the sink gets silence, the queue is left alone */

/* Diagnostic counters, cleared by each report */
static atomic_uint frames_sent;       /* frames of real audio handed to the encoder */
static atomic_uint frames_silent;     /* frames of padding (nothing queued, or held) */
static atomic_uint underruns;         /* reads that came up short while the player was playing */
static atomic_uint reads;             /* calls of the data callback */

/* Connection info, written from BTC callbacks and the control task, read by the UI (under info_lock) */
static SemaphoreHandle_t info_lock;
static esp_bd_addr_t peer_bda;        /* connected sink, or the one being connected */
static bool peer_connected;
static char peer_name[64];
static esp_a2d_conn_hdl_t conn_hdl;
static esp_bd_addr_t saved_bda;       /* remembered sink */
static bool have_saved;
static char saved_name[64];
static esp_bd_addr_t pending_bda;     /* sink picked in the UI, connected by the control task */
static bool have_pending;

/* Scan results, written from the GAP callback and read by the UI (under info_lock) */
static bt_found_t found[BT_MAX_FOUND];
static int found_n;
static atomic_bool scanning;
static atomic_bool connect_failed;

/* Connection control */
static atomic_bool reconnecting;      /* the current connect is our own attempt to reach the remembered sink */
static atomic_bool auto_reconnect;    /* reconnecting is allowed (off after the user disconnected) */
static atomic_bool link_event;        /* connect/disconnect happened: the control task resets its backoff */
static atomic_llong connecting_since; /* esp_timer time the current connect started */
static int64_t next_reconnect;        /* control task only */
static int reconnect_attempts;        /* control task only */

/* Starting the audio stream: after connecting, ask whether the sink is ready, then start it */
typedef enum { MEDIA_IDLE, MEDIA_CHECKING, MEDIA_READY, MEDIA_STARTING, MEDIA_STARTED } media_step_t;
static atomic_int media_step;         /* media_step_t */
static atomic_llong media_not_before; /* esp_timer time before which no stream request is sent */
static int64_t media_deadline;        /* control task only */

/* AVRCP */
static atomic_uint tl;                /* transaction label counter; AVRCP uses 4 bits */
static atomic_bool avrc_ct_up;        /* our controller is connected to the sink's target */
static atomic_bool abs_volume;        /* the sink takes absolute volume */
static atomic_int volume_sent = -1;   /* last level (percent) the sink knows about */

/* ---------------------------------------------------------------- helpers */

static const char *state_names[] = {"off", "starting", "waiting", "connecting", "connected", "streaming", "failed"};

static void set_state(bt_state_t s)
{
    bt_state_t old = atomic_exchange(&state, s);
    if (BT_DIAG && old != s) ESP_LOGI(TAG, "state: %s -> %s", state_names[old], state_names[s]);
}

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

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static void bda_str(const uint8_t *bda, char out[18])
{
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
}

/* ---------------------------------------------------------------- remembered sink (NVS) */

static void save_sink(const esp_bd_addr_t bda, const char *name)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, NVS_SINK, bda, sizeof(esp_bd_addr_t));
    nvs_set_str(h, NVS_SINK_NAME, name);
    nvs_commit(h);
    nvs_close(h);
}

/* Loads the remembered sink into saved_bda/saved_name, and drops the old speaker-mode phone address */
static void load_sink(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_erase_key(h, NVS_OLD_PEER) == ESP_OK) nvs_commit(h);
    size_t len = sizeof(esp_bd_addr_t), name_len = sizeof(saved_name);
    xSemaphoreTake(info_lock, portMAX_DELAY);
    have_saved = nvs_get_blob(h, NVS_SINK, saved_bda, &len) == ESP_OK && len == sizeof(esp_bd_addr_t);
    if (!have_saved || nvs_get_str(h, NVS_SINK_NAME, saved_name, &name_len) != ESP_OK) saved_name[0] = '\0';
    xSemaphoreGive(info_lock);
    nvs_close(h);
}

static void erase_sink(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_key(h, NVS_SINK);
    nvs_erase_key(h, NVS_SINK_NAME);
    nvs_commit(h);
    nvs_close(h);
}

/* Connectable (no longer discoverable: we do the searching) while no sink is connected, so remembered
 * headphones can reconnect by themselves when they are switched on. Closed while one is connected. */
static void set_connectable(bool connectable)
{
    esp_err_t err = esp_bt_gap_set_scan_mode(connectable ? ESP_BT_CONNECTABLE : ESP_BT_NON_CONNECTABLE,
                                             ESP_BT_NON_DISCOVERABLE);
    if (err != ESP_OK) ESP_LOGW(TAG, "set scan mode: %s", esp_err_to_name(err));
}

/* ---------------------------------------------------------------- GAP: discovery, pairing, names */

/* Headphones, speakers, car kits and the like: Audio/Video major class, or the Rendering service bit (some
 * speakers use other classes). Phones and computers also set the Audio service bit, so that one alone is
 * not enough. */
static bool is_audio_sink(uint32_t cod)
{
    if (!esp_bt_gap_is_valid_cod(cod)) return false;
    uint32_t major = esp_bt_gap_get_cod_major_dev(cod);
    if (major == ESP_BT_COD_MAJOR_DEV_PHONE || major == ESP_BT_COD_MAJOR_DEV_COMPUTER) return false;
    return major == ESP_BT_COD_MAJOR_DEV_AV || (esp_bt_gap_get_cod_srvc(cod) & ESP_BT_COD_SRVC_RENDERING);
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

    char addr[18];
    bda_str(res->bda, addr);
    ESP_LOGD(TAG, "inquiry result %s class 0x%06lx rssi %d name \"%s\"", addr, (unsigned long)cod, rssi, name);
    xSemaphoreTake(info_lock, portMAX_DELAY);
    int i = 0;
    while (i < found_n && memcmp(found[i].bda, res->bda, sizeof(esp_bd_addr_t))) i++;
    bool is_new = i == found_n;
    if (is_new) {
        /* New device: only audio sinks, and only if there is room */
        if (!have_cod || !is_audio_sink(cod) || found_n == BT_MAX_FOUND) {
            xSemaphoreGive(info_lock);
            if (have_cod) ESP_LOGI(TAG, "skipped %s class 0x%06lx \"%s\" (not an audio sink)", addr, (unsigned long)cod, name);
            return;
        }
        memset(&found[i], 0, sizeof(found[i]));
        memcpy(found[i].bda, res->bda, sizeof(esp_bd_addr_t));
        found_n++;
    }
    if (name[0]) strlcpy(found[i].name, name, sizeof(found[i].name));
    if (rssi) found[i].rssi = rssi;
    xSemaphoreGive(info_lock);
    if (is_new || name[0])
        ESP_LOGI(TAG, "found sink %s \"%s\" class 0x%06lx, %d dBm", addr, name, (unsigned long)cod, rssi);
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
        ESP_LOGI(TAG, "scan %s (%d sinks)", atomic_load(&scanning) ? "started" : "finished", found_n);
        break;
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) ESP_LOGI(TAG, "paired with %s", param->auth_cmpl.device_name);
        else ESP_LOGW(TAG, "pairing failed: %d", param->auth_cmpl.stat);
        break;
    case ESP_BT_GAP_CFM_REQ_EVT:
        /* Numeric comparison: the device has no way to show/confirm the number, accept it */
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;
    case ESP_BT_GAP_KEY_NOTIF_EVT:
        ESP_LOGI(TAG, "passkey shown on the other side: %06lu", (unsigned long)param->key_notif.passkey);
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        /* Legacy pairing asked for a PIN despite the fixed one: answer 0000 (or sixteen zeros if required) */
        esp_bt_pin_code_t pin;
        memset(pin, '0', sizeof(pin));
        esp_bt_gap_pin_reply(param->pin_req.bda, true, param->pin_req.min_16_digit ? 16 : 4, pin);
        ESP_LOGI(TAG, "legacy pairing: answered PIN %s", param->pin_req.min_16_digit ? "0000000000000000" : "0000");
        break;
    }
    case ESP_BT_GAP_READ_REMOTE_NAME_EVT:
        if (param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
            xSemaphoreTake(info_lock, portMAX_DELAY);
            strlcpy(peer_name, (const char *)param->read_rmt_name.rmt_name, sizeof(peer_name));
            bool is_saved = have_saved && !memcmp(saved_bda, param->read_rmt_name.bda, sizeof(esp_bd_addr_t));
            if (is_saved) strlcpy(saved_name, peer_name, sizeof(saved_name));
            xSemaphoreGive(info_lock);
            if (is_saved) save_sink(param->read_rmt_name.bda, (const char *)param->read_rmt_name.rmt_name);
            ESP_LOGI(TAG, "sink name: %s", param->read_rmt_name.rmt_name);
        }
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------- A2DP source */

/* PCM for the SBC encoder, 44.1 kHz 16-bit stereo, called from the A2DP source task. Never blocks: takes
 * what is queued (whole frames) and pads the rest with silence. buf NULL or len < 0 means "flush". */
static int32_t source_data_cb(uint8_t *buf, int32_t len)
{
    if (!buf || len < 0) return 0;
    atomic_fetch_add(&reads, 1);
    size_t want = (size_t)len & ~3u, got = 0;
    bool held = atomic_load(&hold);
    if (!held && pcm_buf && xSemaphoreTake(pcm_lock, 0) == pdTRUE) {
        size_t have = xStreamBufferBytesAvailable(pcm_buf) & ~3u;
        if (have) got = xStreamBufferReceive(pcm_buf, buf, have < want ? have : want, 0);
        xSemaphoreGive(pcm_lock);
    }
    if (got < (size_t)len) memset(buf + got, 0, len - got);
    atomic_fetch_add(&frames_sent, got / 4);
    atomic_fetch_add(&frames_silent, (len - got) / 4);
    if (got < want && !held && audio_state() == AUDIO_PLAYING) atomic_fetch_add(&underruns, 1);
    return len;
}

static void a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT: {
        esp_a2d_connection_state_t cs = param->conn_stat.state;
        char addr[18];
        bda_str(param->conn_stat.remote_bda, addr);
        if (cs == ESP_A2D_CONNECTION_STATE_CONNECTING) {
            /* Incoming: remembered headphones reconnecting by themselves */
            if (atomic_load(&state) == BT_STATE_WAITING) {
                xSemaphoreTake(info_lock, portMAX_DELAY);
                memcpy(peer_bda, param->conn_stat.remote_bda, sizeof(peer_bda));
                xSemaphoreGive(info_lock);
                atomic_store(&connecting_since, now_us());
                set_state(BT_STATE_CONNECTING);
            }
            ESP_LOGI(TAG, "connecting %s", addr);
        } else if (cs == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            bool unwanted = atomic_load(&reconnecting) && !atomic_load(&auto_reconnect);
            xSemaphoreTake(info_lock, portMAX_DELAY);
            memcpy(peer_bda, param->conn_stat.remote_bda, sizeof(peer_bda));
            peer_connected = true;
            conn_hdl = param->conn_stat.conn_hdl;
            /* Keep the name from the scan or the saved one until the sink tells its own */
            const char *known = "";
            if (have_saved && !memcmp(saved_bda, peer_bda, sizeof(peer_bda))) known = saved_name;
            for (int i = 0; i < found_n; i++)
                if (!memcmp(found[i].bda, peer_bda, sizeof(peer_bda)) && found[i].name[0]) known = found[i].name;
            if (known != peer_name) strlcpy(peer_name, known, sizeof(peer_name));
            memcpy(saved_bda, peer_bda, sizeof(saved_bda));
            have_saved = true;
            strlcpy(saved_name, peer_name, sizeof(saved_name));
            xSemaphoreGive(info_lock);
            save_sink(param->conn_stat.remote_bda, saved_name);
            esp_bt_gap_read_remote_name(param->conn_stat.remote_bda);
            set_connectable(false);
            atomic_store(&connect_failed, false);
            atomic_store(&reconnecting, false);
            atomic_store(&auto_reconnect, true);   /* this sink is reconnected if the link drops */
            atomic_store(&link_event, true);
            atomic_store(&media_step, MEDIA_IDLE);
            atomic_store(&media_not_before, now_us() + MEDIA_DELAY_MS * 1000LL);
            set_state(BT_STATE_CONNECTED);
            status_set_bluetooth(true);
            ESP_LOGI(TAG, "connected to %s (%s), audio MTU %u", addr, saved_name, param->conn_stat.audio_mtu);
            /* The user pressed Disconnect while this reconnect attempt was under way */
            if (unwanted) esp_a2d_source_disconnect(param->conn_stat.remote_bda);
        } else if (cs == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            bool was_connected;
            xSemaphoreTake(info_lock, portMAX_DELAY);
            was_connected = peer_connected;
            peer_connected = false;
            peer_name[0] = '\0';
            xSemaphoreGive(info_lock);
            atomic_store(&media_step, MEDIA_IDLE);
            atomic_store(&avrc_ct_up, false);
            atomic_store(&abs_volume, false);
            status_set_bluetooth(false);
            /* A disconnect while connecting means the connect failed (sink off or out of range, pairing refused);
             * only reported for connects the user asked for */
            if (atomic_load(&state) == BT_STATE_CONNECTING && !atomic_load(&reconnecting))
                atomic_store(&connect_failed, true);
            atomic_store(&reconnecting, false);
            atomic_store(&link_event, true);
            /* Back to waiting, unless the stack is being shut down. After the user pressed Disconnect the sink
             * may not come back by itself either: stay closed until a connect is picked or Bluetooth restarts. */
            if (atomic_load(&mode) == BT_MODE_ON && atomic_load(&state) != BT_STATE_STARTING) {
                set_connectable(atomic_load(&auto_reconnect));
                set_state(BT_STATE_WAITING);
            }
            ESP_LOGI(TAG, "%s %s (%s)", was_connected ? "disconnected from" : "could not connect to", addr,
                     param->conn_stat.disc_rsn == ESP_A2D_DISC_RSN_ABNORMAL ? "link lost" : "normal");
        }
        break;
    }
    case ESP_A2D_AUDIO_STATE_EVT:
        if (param->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED) {
            atomic_store(&media_step, MEDIA_STARTED);
            atomic_store(&underruns, 0);
            set_state(BT_STATE_STREAMING);
            ESP_LOGI(TAG, "audio stream started");
        } else {
            /* Suspended (by the sink, or before a disconnect): the control task starts it again */
            atomic_store(&media_step, MEDIA_IDLE);
            atomic_store(&media_not_before, now_us() + MEDIA_RETRY_MS * 1000LL);
            if (atomic_load(&state) == BT_STATE_STREAMING) set_state(BT_STATE_CONNECTED);
            ESP_LOGI(TAG, "audio stream suspended");
        }
        break;
    case ESP_A2D_MEDIA_CTRL_ACK_EVT: {
        bool ok = param->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS;
        if (param->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY) {
            atomic_store(&media_step, ok ? MEDIA_READY : MEDIA_IDLE);
        } else if (param->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_START && !ok) {
            atomic_store(&media_step, MEDIA_IDLE);   /* success is confirmed by the audio state event */
        }
        if (!ok) atomic_store(&media_not_before, now_us() + MEDIA_RETRY_MS * 1000LL);
        if (BT_DIAG) ESP_LOGI(TAG, "stream request %d: %s", param->media_ctrl_stat.cmd, ok ? "ok" : "refused");
        break;
    }
    case ESP_A2D_AUDIO_CFG_EVT:
        if (param->audio_cfg.mcc.type == ESP_A2D_MCT_SBC) {
            const esp_a2d_cie_sbc_t *s = &param->audio_cfg.mcc.cie.sbc_info;
            ESP_LOGI(TAG, "SBC config: freq 0x%x, mode 0x%x, blocks 0x%x, subbands 0x%x, bitpool %u..%u", s->samp_freq,
                     s->ch_mode, s->block_len, s->num_subbands, s->min_bitpool, s->max_bitpool);
        }
        break;
    case ESP_A2D_REPORT_SNK_DELAY_VALUE_EVT:
        ESP_LOGI(TAG, "sink reports a delay of %u.%u ms", param->a2d_report_delay_value_stat.delay_value / 10,
                 param->a2d_report_delay_value_stat.delay_value % 10);
        break;
#ifdef CONFIG_BT_A2DP_AUDIO_STATS
    case ESP_A2D_AUDIO_STATS_EVT:
        if (param->audio_stats.status == ESP_OK)
            ESP_LOGI(TAG, "diag: A2DP packets queued %lu, dropped %lu (max burst %lu, glitches %lu)",
                     (unsigned long)param->audio_stats.stats.handled_pkts, (unsigned long)param->audio_stats.stats.lost_pkts,
                     (unsigned long)param->audio_stats.stats.lost_pkts_burst_max,
                     (unsigned long)param->audio_stats.stats.glitch_count);
        break;
#endif
    default:
        break;
    }
}

/* ---------------------------------------------------------------- AVRCP controller: volume on the sink */

/* Our controller talks to the sink's target: it sends the knob level as absolute volume, and registers for
 * the sink's volume changes (its own +/- buttons), which then set the knob level */
static void avrc_ct_cb(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param)
{
    switch (event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT:
        atomic_store(&avrc_ct_up, param->conn_stat.connected);
        atomic_store(&abs_volume, false);
        atomic_store(&volume_sent, -1);
        if (param->conn_stat.connected) esp_avrc_ct_send_get_rn_capabilities_cmd(next_tl());
        if (BT_DIAG) ESP_LOGI(TAG, "AVRCP controller %s", param->conn_stat.connected ? "connected" : "disconnected");
        break;
    case ESP_AVRC_CT_REMOTE_FEATURES_EVT:
        if (BT_DIAG) ESP_LOGI(TAG, "AVRCP sink features 0x%lx, target flags 0x%x", (unsigned long)param->rmt_feats.feat_mask,
                              param->rmt_feats.tg_feat_flag);
        break;
    case ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT: {
        esp_avrc_rn_evt_cap_mask_t caps = param->get_rn_caps_rsp.evt_set;
        bool vol = esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_TEST, &caps, ESP_AVRC_RN_VOLUME_CHANGE);
        atomic_store(&abs_volume, vol);
        if (vol) esp_avrc_ct_send_register_notification_cmd(next_tl(), ESP_AVRC_RN_VOLUME_CHANGE, 0);
        ESP_LOGI(TAG, "sink %s absolute volume (notification caps 0x%x)", vol ? "supports" : "has no", caps.bits);
        break;
    }
    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
        if (param->change_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
            int pct = avrc_to_percent(param->change_ntf.event_parameter.volume);
            atomic_store(&volume_sent, pct);   /* the sink already has this level */
            audio_set_volume(pct);
            ESP_LOGI(TAG, "volume changed on the sink: %d%%", pct);
            esp_avrc_ct_send_register_notification_cmd(next_tl(), ESP_AVRC_RN_VOLUME_CHANGE, 0);
        }
        break;
    case ESP_AVRC_CT_SET_ABSOLUTE_VOLUME_RSP_EVT:
        ESP_LOGD(TAG, "sink volume set to %d%%", avrc_to_percent(param->set_volume_rsp.volume));
        break;
    default:
        break;
    }
}

/* Called periodically by the control task: sends knob volume changes to the sink */
static void sync_volume(void)
{
    if (!atomic_load(&abs_volume) || !atomic_load(&avrc_ct_up)) return;
    int pct = audio_volume();
    if (pct == atomic_load(&volume_sent)) return;
    atomic_store(&volume_sent, pct);
    esp_avrc_ct_send_set_absolute_volume_cmd(next_tl(), percent_to_avrc(pct));
}

/* ---------------------------------------------------------------- AVRCP target: the sink's buttons */

/* A button on the headphones. Play and pause both toggle: many headphones have a single button and send
 * whichever they think fits, and they cannot know our state (no play-status notifications, see above). */
static void sink_button(uint8_t key)
{
    audio_state_t st = audio_state();
    switch (key) {
    case ESP_AVRC_PT_CMD_PLAY:
    case ESP_AVRC_PT_CMD_PAUSE:
        if (st == AUDIO_PAUSED) audio_pause(false);
        else if (st == AUDIO_PLAYING || st == AUDIO_LOADING) audio_pause(true);
        break;
    case ESP_AVRC_PT_CMD_STOP:
        audio_stop();
        break;
    case ESP_AVRC_PT_CMD_FORWARD:
        audio_next();
        break;
    case ESP_AVRC_PT_CMD_BACKWARD:
        audio_previous();
        break;
    default:
        break;
    }
}

static void avrc_tg_cb(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param)
{
    switch (event) {
    case ESP_AVRC_TG_CONNECTION_STATE_EVT:
        if (BT_DIAG) ESP_LOGI(TAG, "AVRCP target %s", param->conn_stat.connected ? "connected" : "disconnected");
        break;
    case ESP_AVRC_TG_PASSTHROUGH_CMD_EVT:
        ESP_LOGI(TAG, "button 0x%02x %s", param->psth_cmd.key_code, param->psth_cmd.key_state ? "released" : "pressed");
        if (param->psth_cmd.key_state == ESP_AVRC_PT_CMD_STATE_PRESSED) sink_button(param->psth_cmd.key_code);
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------- stack start / stop */

/* Shuts down whatever part of the stack is running, in reverse order of start_stack() */
static void stop_stack(void)
{
    set_state(BT_STATE_STARTING);   /* "busy": keeps the disconnect handler from going back to waiting */
    if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED) {
        xSemaphoreTake(info_lock, portMAX_DELAY);
        bool connected = peer_connected;
        esp_bd_addr_t bda;
        memcpy(bda, peer_bda, sizeof(bda));
        xSemaphoreGive(info_lock);
        if (connected) {
            /* Polite disconnect so the sink does not wait for a link timeout */
            esp_a2d_source_disconnect(bda);
            for (int i = 0; i < 20 && peer_connected; i++) vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (atomic_load(&scanning)) esp_bt_gap_cancel_discovery();
        /* AVRCP first: Bluedroid wants it gone before A2DP */
        esp_avrc_ct_deinit();
        esp_avrc_tg_deinit();
        esp_a2d_source_deinit();
        vTaskDelay(pdMS_TO_TICKS(200));   /* profile deinit completes asynchronously in the BTC task */
        esp_bluedroid_disable();
    }
    if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_INITIALIZED) esp_bluedroid_deinit();
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED) esp_bt_controller_disable();
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_INITED) esp_bt_controller_deinit();

    atomic_store(&media_step, MEDIA_IDLE);
    atomic_store(&avrc_ct_up, false);
    atomic_store(&abs_volume, false);
    atomic_store(&scanning, false);
    atomic_store(&reconnecting, false);
    xSemaphoreTake(info_lock, portMAX_DELAY);
    peer_connected = false;
    have_pending = false;
    xSemaphoreGive(info_lock);
    stack_up = false;
    status_set_bluetooth(false);   /* in case the disconnect event never came */
    power_activity(POWER_ACT_BT, false);
    set_state(BT_STATE_OFF);
    ESP_LOGI(TAG, "stopped");
    report_memory("Bluetooth off");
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
    set_state(BT_STATE_STARTING);
    report_memory("before Bluetooth start");
    /* Classic Bluetooth keeps the chip out of light sleep while it runs */
    power_activity(POWER_ACT_BT, true);
    if (!pcm_buf) pcm_buf = xStreamBufferCreateWithCaps(PCM_BYTES, 1, MALLOC_CAP_SPIRAM);
    if (!pcm_lock) pcm_lock = xSemaphoreCreateMutex();
    if (!pcm_buf || !pcm_lock) goto fail;
    xStreamBufferReset(pcm_buf);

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

    /* AVRCP before A2DP, as Bluedroid expects. The controller sets the sink's volume; the target takes the
     * sink's buttons. (Bluedroid's target cannot offer play-status notifications, only volume ones, so the
     * sink is not told when playback pauses; see sink_button().) */
    CHECK(esp_avrc_ct_register_callback(avrc_ct_cb));
    CHECK(esp_avrc_ct_init());
    CHECK(esp_avrc_tg_register_callback(avrc_tg_cb));
    CHECK(esp_avrc_tg_init());
    esp_avrc_psth_bit_mask_t keys = {0};
    const esp_avrc_pt_cmd_t wanted[] = {ESP_AVRC_PT_CMD_PLAY, ESP_AVRC_PT_CMD_PAUSE, ESP_AVRC_PT_CMD_STOP,
                                        ESP_AVRC_PT_CMD_FORWARD, ESP_AVRC_PT_CMD_BACKWARD};
    for (size_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++)
        esp_avrc_psth_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &keys, wanted[i]);
    CHECK(esp_avrc_tg_set_psth_cmd_filter(ESP_AVRC_PSTH_FILTER_SUPPORTED_CMD, &keys));

    CHECK(esp_a2d_register_callback(a2d_cb));
    CHECK(esp_a2d_source_init());
    CHECK(esp_a2d_source_register_data_callback(source_data_cb));

    /* Show up as a portable audio player (Audio/Video major class) */
    esp_bt_cod_t cod = {
        .major = ESP_BT_COD_MAJOR_DEV_AV,
        .minor = 0x07,                    /* Audio/Video minor class: portable audio */
        .service = ESP_BT_COD_SRVC_AUDIO, /* values are relative to the field */
    };
    esp_bt_gap_set_cod(cod, ESP_BT_INIT_COD);
    set_connectable(true);

    load_sink();
    stack_up = true;
    atomic_store(&auto_reconnect, true);
    next_reconnect = 0;   /* try the remembered sink right away */
    reconnect_attempts = 0;
    set_state(BT_STATE_WAITING);
    char name[64];
    bt_saved_name(name, sizeof(name));
    ESP_LOGI(TAG, "ready as \"%s\"; remembered sink: %s", BT_DEVICE_NAME, have_saved ? (name[0] ? name : "(unnamed)") : "none");
    report_memory("Bluetooth on");
    return;

fail:
    stop_stack();
    set_state(BT_STATE_FAILED);
}

/* Starts a connect to bda; reconnect marks our own attempts to reach the remembered sink */
static void start_connect(const esp_bd_addr_t bda, const char *name, bool reconnect)
{
    xSemaphoreTake(info_lock, portMAX_DELAY);
    memcpy(peer_bda, bda, sizeof(peer_bda));
    strlcpy(peer_name, name, sizeof(peer_name));
    xSemaphoreGive(info_lock);
    atomic_store(&reconnecting, reconnect);
    atomic_store(&connecting_since, now_us());
    set_state(BT_STATE_CONNECTING);
    char addr[18];
    bda_str(bda, addr);
    ESP_LOGI(TAG, "%s %s \"%s\"", reconnect ? "reconnecting to" : "connecting to", addr, name);
    esp_bd_addr_t a;
    memcpy(a, bda, sizeof(a));
    if (esp_a2d_source_connect(a) != ESP_OK) {
        ESP_LOGW(TAG, "connect request refused");
        atomic_store(&reconnecting, false);
        if (!reconnect) atomic_store(&connect_failed, true);
        set_state(BT_STATE_WAITING);
    }
}

/* Connect picked in the UI: waits until no other connect is running, then replaces any current sink */
static void run_pending(void)
{
    xSemaphoreTake(info_lock, portMAX_DELAY);
    bool pending = have_pending;
    esp_bd_addr_t bda;
    memcpy(bda, pending_bda, sizeof(bda));
    char name[sizeof(found[0].name)] = "";
    for (int i = 0; i < found_n; i++)
        if (!memcmp(found[i].bda, bda, sizeof(bda))) strlcpy(name, found[i].name, sizeof(name));
    bool same = peer_connected && !memcmp(peer_bda, bda, sizeof(bda));
    bool connected = peer_connected;
    esp_bd_addr_t current;
    memcpy(current, peer_bda, sizeof(current));
    xSemaphoreGive(info_lock);
    if (!pending) return;
    bt_state_t st = atomic_load(&state);
    if (same) {
        xSemaphoreTake(info_lock, portMAX_DELAY);
        have_pending = false;   /* already there */
        xSemaphoreGive(info_lock);
    } else if (st == BT_STATE_WAITING) {
        if (atomic_load(&scanning)) {
            esp_bt_gap_cancel_discovery();   /* inquiry and paging don't mix well; wait for it to stop */
            return;
        }
        xSemaphoreTake(info_lock, portMAX_DELAY);
        have_pending = false;
        xSemaphoreGive(info_lock);
        start_connect(bda, name, false);
    } else if (connected && (st == BT_STATE_CONNECTED || st == BT_STATE_STREAMING)) {
        esp_a2d_source_disconnect(current);   /* the new one follows once this link is down */
    }
}

/* Reconnects to the remembered sink with a growing delay, while nothing else is going on */
static void run_reconnect(int64_t now)
{
    if (atomic_exchange(&link_event, false)) {
        /* A link came up or went down: start the backoff over (first retry soon after a drop) */
        reconnect_attempts = 0;
        next_reconnect = now + reconnect_delay_ms[0] * 1000LL;
        if (atomic_load(&state) == BT_STATE_CONNECTED) report_memory("sink connected");
    }
    bt_state_t st = atomic_load(&state);
    if (st == BT_STATE_CONNECTING && now - atomic_load(&connecting_since) > CONNECT_TIMEOUT_MS * 1000LL) {
        ESP_LOGW(TAG, "connect timed out");
        if (!atomic_load(&reconnecting)) atomic_store(&connect_failed, true);
        atomic_store(&reconnecting, false);
        set_state(BT_STATE_WAITING);
        return;
    }
    if (st != BT_STATE_WAITING || atomic_load(&scanning) || !atomic_load(&auto_reconnect) || now < next_reconnect) return;
    xSemaphoreTake(info_lock, portMAX_DELAY);
    bool saved = have_saved && !have_pending;
    esp_bd_addr_t bda;
    memcpy(bda, saved_bda, sizeof(bda));
    char name[sizeof(saved_name)];
    strlcpy(name, saved_name, sizeof(name));
    xSemaphoreGive(info_lock);
    if (!saved) return;
    int n = sizeof(reconnect_delay_ms) / sizeof(reconnect_delay_ms[0]);
    reconnect_attempts++;
    next_reconnect = now + reconnect_delay_ms[reconnect_attempts < n ? reconnect_attempts : n - 1] * 1000LL;
    start_connect(bda, name, true);
}

/* Starts the audio stream once a sink is connected (and again if it gets suspended) */
static void run_media(int64_t now)
{
    bt_state_t st = atomic_load(&state);
    media_step_t step = atomic_load(&media_step);
    if (st != BT_STATE_CONNECTED) return;
    switch (step) {
    case MEDIA_IDLE:
        if (now < atomic_load(&media_not_before)) break;
        atomic_store(&media_step, MEDIA_CHECKING);
        media_deadline = now + MEDIA_TIMEOUT_MS * 1000LL;
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        break;
    case MEDIA_READY:
        atomic_store(&media_step, MEDIA_STARTING);
        media_deadline = now + MEDIA_TIMEOUT_MS * 1000LL;
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
        break;
    case MEDIA_CHECKING:
    case MEDIA_STARTING:
        if (now > media_deadline) {
            ESP_LOGW(TAG, "no answer to the stream request, retrying");
            atomic_store(&media_step, MEDIA_IDLE);
            atomic_store(&media_not_before, now + MEDIA_RETRY_MS * 1000LL);
        }
        break;
    default:
        break;
    }
}

/* One line of counters while connected, so a silent or choppy link can be diagnosed from the serial log */
static void run_diag(int64_t now)
{
    static int64_t last;
    if (!BT_DIAG || now - last < DIAG_PERIOD_MS * 1000LL) return;
    int64_t span = now - last;
    last = now;
    bt_state_t st = atomic_load(&state);
    unsigned sent = atomic_exchange(&frames_sent, 0), silent = atomic_exchange(&frames_silent, 0);
    unsigned under = atomic_exchange(&underruns, 0), calls = atomic_exchange(&reads, 0);
    if (st != BT_STATE_CONNECTED && st != BT_STATE_STREAMING) return;
    size_t queued = bt_audio_queued();
    ESP_LOGI(TAG, "diag: %s, sent %u frames (%u kbps PCM), silence %u frames, %u reads, underruns %u, buffer %u%% "
             "(%u B), output %s, volume %d%%%s",
             state_names[st], sent, (unsigned)((uint64_t)sent * 32 * 1000 / (span ? span : 1)), silent, calls, under,
             (unsigned)(queued * 100 / PCM_BYTES), (unsigned)queued, output_is_bluetooth() ? "Bluetooth" : "DAC",
             audio_volume(), atomic_load(&abs_volume) ? " (absolute)" : " (scaled PCM)");
#ifdef CONFIG_BT_A2DP_AUDIO_STATS
    if (st == BT_STATE_STREAMING) esp_a2d_get_audio_stats(conn_hdl);
#endif
}

/* Control task: applies mode changes and runs the connection, stream, volume and diagnostics steps */
static void ctl_task(void *arg)
{
    for (;;) {
        bt_mode_t want;
        if (xQueueReceive(mode_q, &want, pdMS_TO_TICKS(CTL_PERIOD_MS)) == pdTRUE) {
            if (stack_up) stop_stack();
            if (want != BT_MODE_OFF) start_stack();
        }
        if (!stack_up) continue;
        int64_t now = now_us();
        run_pending();
        run_reconnect(now);
        run_media(now);
        sync_volume();
        run_diag(now);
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
    if (!stack_up || !info_lock) return;
    xSemaphoreTake(info_lock, portMAX_DELAY);
    memcpy(pending_bda, bda, sizeof(pending_bda));
    have_pending = true;
    xSemaphoreGive(info_lock);
    atomic_store(&connect_failed, false);
    /* The control task connects as soon as nothing else is in the way */
}

bool bt_connect_failed(void)
{
    return atomic_load(&connect_failed);
}

bool bt_reconnecting(void)
{
    return atomic_load(&reconnecting) && atomic_load(&state) == BT_STATE_CONNECTING;
}

void bt_disconnect(void)
{
    if (!info_lock) return;
    atomic_store(&auto_reconnect, false);
    xSemaphoreTake(info_lock, portMAX_DELAY);
    have_pending = false;
    bool connected = peer_connected;
    esp_bd_addr_t bda;
    memcpy(bda, peer_bda, sizeof(bda));
    xSemaphoreGive(info_lock);
    if (connected && stack_up) esp_a2d_source_disconnect(bda);
}

void bt_forget(void)
{
    if (!info_lock) return;
    bt_disconnect();
    xSemaphoreTake(info_lock, portMAX_DELAY);
    bool saved = have_saved;
    esp_bd_addr_t bda;
    memcpy(bda, saved_bda, sizeof(bda));
    have_saved = false;
    saved_name[0] = '\0';
    xSemaphoreGive(info_lock);
    erase_sink();
    if (saved && stack_up) esp_bt_gap_remove_bond_device(bda);
    ESP_LOGI(TAG, "remembered sink forgotten");
}

esp_err_t bt_init(void)
{
    info_lock = xSemaphoreCreateMutex();
    mode_q = xQueueCreate(2, sizeof(bt_mode_t));
    if (!info_lock || !mode_q || xTaskCreatePinnedToCore(ctl_task, "bt_ctl", CTL_STACK, NULL, 4, NULL, 0) != pdPASS)
        return ESP_ERR_NO_MEM;
    bt_mode_t saved = settings_get()->bt_mode == BT_MODE_ON ? BT_MODE_ON : BT_MODE_OFF;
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
    set_state(BT_STATE_STARTING);   /* immediate feedback; the task sets the real state */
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
    bt_state_t st = atomic_load(&state);
    xSemaphoreTake(info_lock, portMAX_DELAY);
    strlcpy(out, peer_connected || st == BT_STATE_CONNECTING ? peer_name : "", n);
    xSemaphoreGive(info_lock);
}

void bt_saved_name(char *out, size_t n)
{
    if (!info_lock) {
        out[0] = '\0';
        return;
    }
    xSemaphoreTake(info_lock, portMAX_DELAY);
    strlcpy(out, have_saved ? saved_name : "", n);
    xSemaphoreGive(info_lock);
}

bool bt_volume_absolute(void)
{
    return atomic_load(&abs_volume) && atomic_load(&avrc_ct_up);
}

bool bt_audio_ready(void)
{
    return atomic_load(&state) == BT_STATE_STREAMING;
}

size_t bt_audio_write(const int16_t *pcm, size_t frames, unsigned timeout_ms)
{
    if (!pcm_buf) return 0;
    /* Partial writes stay whole frames: the reader only takes multiples of 4 bytes and the size is one too */
    return xStreamBufferSend(pcm_buf, pcm, frames * 4, pdMS_TO_TICKS(timeout_ms)) / 4;
}

void bt_audio_flush(void)
{
    if (!pcm_buf) return;
    xSemaphoreTake(pcm_lock, portMAX_DELAY);
    xStreamBufferReset(pcm_buf);
    xSemaphoreGive(pcm_lock);
}

void bt_audio_hold(bool on)
{
    atomic_store(&hold, on);
}

size_t bt_audio_queued(void)
{
    return pcm_buf ? xStreamBufferBytesAvailable(pcm_buf) : 0;
}

size_t bt_audio_capacity(void)
{
    return PCM_BYTES;
}
