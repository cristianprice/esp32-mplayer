/* Wi-Fi station manager. See net.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "net.h"
#include "status.h"
#include "report.h"
#include "power.h"
#include "clock.h"

static const char *TAG = "net";

#define MAX_RETRIES   5      /* automatic reconnect attempts before giving up until the user retries */
#define RETRY_DELAY_US (3 * 1000 * 1000)
#define RSSI_POLL_US   (10 * 1000 * 1000)   /* how often the signal icon is refreshed while connected */

static bool connecting;       /* a connection attempt is in progress */
static bool connected;        /* we have an IP address */
static int retries;           /* failed attempts since the last success or user request */
static char ssid_now[33];     /* network we are connected / connecting to */
static char ip_now[16];       /* dotted IP address while connected */
static char status_buf[64];   /* backing store for net_status_text() */
static esp_timer_handle_t retry_timer;
static esp_timer_handle_t rssi_timer;

/* Pushes the current state (and signal strength) to the status-bar icon */
static void update_icon(void)
{
    int rssi = 0;
    wifi_ap_record_t ap;
    if (connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) rssi = ap.rssi;
    status_set_network(connected ? NET_CONNECTED : NET_DISCONNECTED, rssi);
}

static void retry_cb(void *arg)
{
    esp_wifi_connect();
}

static void rssi_cb(void *arg)
{
    if (connected) update_icon();
}

/* Handles Wi-Fi and IP events from the ESP-IDF event loop */
static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        /* Reconnect to the network saved by a previous run, if any */
        wifi_config_t cfg;
        if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK && cfg.sta.ssid[0]) {
            strlcpy(ssid_now, (const char *)cfg.sta.ssid, sizeof(ssid_now));
            connecting = true;
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        connected = false;
        ip_now[0] = 0;
        if (connecting && retries++ < MAX_RETRIES) {
            esp_timer_start_once(retry_timer, RETRY_DELAY_US);   /* try again shortly */
        } else {
            connecting = false;   /* gave up (wrong password / out of range) */
            ESP_LOGW(TAG, "giving up on '%s'", ssid_now);
        }
        update_icon();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = data;
        snprintf(ip_now, sizeof(ip_now), IPSTR, IP2STR(&ev->ip_info.ip));
        connected = true;
        connecting = false;
        retries = 0;
        ESP_LOGI(TAG, "connected to '%s', ip %s", ssid_now, ip_now);
        report_set(REPORT_WIFI, "connected to '%s' %s", ssid_now, ip_now);
        update_icon();
        clock_sync_start();   /* fetch the time now that the internet is reachable */
    }
}

esp_err_t net_init(void)
{
    /* Standard ESP-IDF station bring-up */
    esp_err_t e = esp_netif_init();
    if (e == ESP_OK) e = esp_event_loop_create_default();
    if (e != ESP_OK) goto fail;
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    e = esp_wifi_init(&wc);
    if (e != ESP_OK) goto fail;
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);

    const esp_timer_create_args_t ra = {.callback = retry_cb, .name = "wifi_retry"};
    const esp_timer_create_args_t sa = {.callback = rssi_cb, .name = "wifi_rssi"};
    esp_timer_create(&ra, &retry_timer);
    esp_timer_create(&sa, &rssi_timer);
    esp_timer_start_periodic(rssi_timer, RSSI_POLL_US);

    e = esp_wifi_set_mode(WIFI_MODE_STA);
    if (e == ESP_OK) e = esp_wifi_start();   /* triggers WIFI_EVENT_STA_START */
    if (e != ESP_OK) goto fail;
    status_set_network(NET_DISCONNECTED, 0);
    report_set(REPORT_WIFI, "started (no network yet)");
    return ESP_OK;
fail:
    report_set(REPORT_WIFI, "FAILED %s", esp_err_to_name(e));
    return e;
}

/* qsort order: strongest signal first */
static int by_rssi(const void *a, const void *b)
{
    return ((const net_ap_t *)b)->rssi - ((const net_ap_t *)a)->rssi;
}

int net_scan(net_ap_t *out, int max)
{
    /* Blocking scan; the result list is allocated by us from PSRAM-friendly heap and freed below */
    power_activity(POWER_ACT_SCAN, true);   /* keep the CPU fast and awake for the few seconds the scan takes */
    esp_err_t scan_err = esp_wifi_scan_start(NULL, true);
    power_activity(POWER_ACT_SCAN, false);  /* own flag: ending a scan no longer clears FTP's (it used to share one) */
    if (scan_err != ESP_OK) return 0;
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    if (n > 24) n = 24;   /* plenty for a small round list */
    wifi_ap_record_t *recs = calloc(n ? n : 1, sizeof(*recs));
    if (!recs) return 0;
    esp_wifi_scan_get_ap_records(&n, recs);

    int count = 0;
    for (int i = 0; i < n && count < max; i++) {
        if (!recs[i].ssid[0]) continue;   /* hidden network */
        bool dup = false;                 /* same name on several access points: keep the first (strongest) */
        for (int k = 0; k < count; k++)
            if (!strcmp(out[k].ssid, (const char *)recs[i].ssid)) dup = true;
        if (dup) continue;
        strlcpy(out[count].ssid, (const char *)recs[i].ssid, sizeof(out[count].ssid));
        out[count].rssi = recs[i].rssi;
        out[count].secure = recs[i].authmode != WIFI_AUTH_OPEN;
        count++;
    }
    free(recs);
    qsort(out, count, sizeof(*out), by_rssi);
    return count;
}

esp_err_t net_connect(const char *ssid, const char *pass)
{
    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, ssid, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, pass, sizeof(cfg.sta.password));
    cfg.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;   /* refuse weaker security than asked */
    cfg.sta.pmf_cfg.capable = true;
    esp_err_t e = esp_wifi_set_config(WIFI_IF_STA, &cfg);   /* also saved to NVS by the driver */
    if (e != ESP_OK) return e;

    strlcpy(ssid_now, ssid, sizeof(ssid_now));
    retries = 0;
    connecting = true;
    esp_timer_stop(retry_timer);
    esp_wifi_disconnect();   /* the DISCONNECTED event restarts the attempt through the retry timer */
    /* If we were not connected, no disconnect event comes, so start directly */
    if (!connected) esp_wifi_connect();
    return ESP_OK;
}

const char *net_status_text(void)
{
    if (connected) snprintf(status_buf, sizeof(status_buf), "Connected: %s", ssid_now);
    else if (connecting) snprintf(status_buf, sizeof(status_buf), "Connecting...");
    else snprintf(status_buf, sizeof(status_buf), "Not connected");
    return status_buf;
}

const char *net_ip(void)
{
    return ip_now;
}

bool net_connecting(void)
{
    return connecting;
}

bool net_connected(void)
{
    return connected;
}
