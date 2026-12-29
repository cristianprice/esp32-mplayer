/*
 * Captive-portal Wi-Fi provisioning. See portal.h.
 *
 * Tasks: one "portal" task does everything that can block or touch Wi-Fi: the start-up scan, raising and
 * lowering the access point, the DNS server loop (its 200 ms receive timeout doubles as the poll period
 * for the flags below), net_connect(), rescans and the final teardown. The esp_http_server task only
 * renders pages and passes the submitted network to the portal task through connect_req / rescan_req.
 * httpd_stop() is therefore always called from the portal task, never from a handler (that would
 * deadlock) or from the LVGL task.
 *
 * Locking: the scan list and the submitted SSID/password are shared with the HTTP handlers and the UI;
 * they are copied under a spinlock (short memcpy only). The state and flags are single words.
 *
 * Memory: nothing big is static. The scan lists and DNS buffers (about 2 KB) are allocated when the portal
 * starts and freed when it stops; the HTTP server keeps few sockets and the page is sent in small chunks.
 * The task stack stays in internal RAM because net_connect() writes the credentials to flash.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "net.h"
#include "portal.h"
#include "portal_proto.h"
#include "power.h"

static const char *TAG = "portal";

#define AP_MAX_CLIENTS     2      /* a phone, plus one spare (e.g. a laptop) */
#define MAX_APS            16     /* networks listed on the page */
#define POLL_MS            200    /* DNS receive timeout, i.e. how quickly flags are noticed */
#define TASK_STACK         6144
#define BODY_MAX           256    /* longest accepted form body: names and password URL-encoded */
#define CONNECT_TIMEOUT_US (45LL * 1000 * 1000)       /* backstop; net gives up by itself after ~5 retries */
#define CLOSE_DELAY_US     (8LL * 1000 * 1000)        /* after success: time for the phone to show "done" */
#define IDLE_TIMEOUT_US    (10LL * 60 * 1000 * 1000)  /* close when no phone has been joined this long */
#define CLIENT_POLL_US     (1000 * 1000)

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static volatile portal_state_t state;
static volatile bool running;      /* the portal task exists */
static volatile bool stop_req;     /* portal_stop() was called */
static volatile bool connect_req;  /* the page sent a network: target_ssid / pending_pass are filled */
static volatile bool rescan_req;   /* the page asked for a new scan */
static volatile int clients;       /* stations joined to our AP */
static const char *volatile form_error;   /* why the last submit was refused, shown above the form */

static char ap_name[16];           /* "mplayer-1A2B" */
static char ap_ip[16];             /* "192.168.4.1" */
static uint8_t ap_ip4[4];          /* same, as DNS answer bytes */
static char portal_uri[32];        /* "http://192.168.4.1/": redirect target and DHCP option 114 (the DHCP
                                      server keeps this pointer, so it must stay valid) */
static char target_ssid[33];       /* network sent by the phone (lock) */
static char pending_pass[64];      /* its password until the portal task takes it (lock), then wiped */

static net_ap_t *aps;              /* scan list shown on the page (lock) */
static int ap_count;

/* Resources owned by the portal task while it runs */
static esp_netif_t *ap_netif;
static httpd_handle_t http;
static int dns_sock = -1;

/* ---------------- HTML page ---------------- */

/* Orange on black like the device; no external resources (the phone has no internet on our AP) and no
 * JavaScript, so it works in every captive-portal mini browser. */
static const char PAGE_HEAD[] =
    "<!DOCTYPE html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'><title>mplayer Wi-Fi setup</title>"
    "<style>body{background:#000;color:#ffa733;font:17px sans-serif;margin:0 auto;max-width:420px;padding:16px}"
    "h1{color:#ff8c00;font-size:1.3em}.m{color:#a86a1c}.e{color:#ff5a36}"
    "label{display:block;border:2px solid #7a4400;border-radius:12px;padding:10px;margin:6px 0}"
    "input[type=text],input[type=password]{width:100%;box-sizing:border-box;padding:10px;margin:6px 0;"
    "background:#000;color:#ffa733;border:2px solid #ff8c00;border-radius:8px;font-size:1em}"
    "button{width:100%;padding:12px;margin-top:10px;background:#ff8c00;color:#000;border:0;border-radius:24px;"
    "font-size:1.1em}a{color:#ff8c00}</style>";
static const char PAGE_TOP[] = "</head><body><h1>mplayer Wi-Fi setup</h1>";
static const char PAGE_END[] = "</body></html>";
static const char FORM_END[] =
    "<p>Other network (hidden or not listed):</p>"
    "<input type=text name=o maxlength=32 placeholder='Network name' autocapitalize=none autocorrect=off>"
    "<input type=password name=p maxlength=63 placeholder='Password (empty if open)'>"
    "<button type=submit>Connect</button></form><p><a href=/rescan>Scan again</a></p>";

static const char *signal_word(int rssi)
{
    return rssi >= -60 ? "strong" : rssi >= -75 ? "good" : "weak";
}

/* Starts an HTML response; refresh makes the browser reload the page every 2 s (progress without JS) */
static void send_head(httpd_req_t *req, bool refresh)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, PAGE_HEAD);
    if (refresh) httpd_resp_sendstr_chunk(req, "<meta http-equiv=refresh content=2>");
    httpd_resp_sendstr_chunk(req, PAGE_TOP);
}

/* Network list (radio buttons), manual name, password and Connect */
static void send_form(httpd_req_t *req)
{
    net_ap_t list[MAX_APS];
    portENTER_CRITICAL(&lock);
    int n = aps ? ap_count : 0;
    if (n) memcpy(list, aps, n * sizeof(*list));
    portEXIT_CRITICAL(&lock);

    char esc[sizeof(list[0].ssid) * 6];   /* html_escape worst case */
    char line[2 * sizeof(esc) + 160];
    httpd_resp_sendstr_chunk(req, "<form method=post action=/connect>");
    httpd_resp_sendstr_chunk(req, n ? "<p>Choose your network:</p>" : "<p class=m>No networks found.</p>");
    for (int i = 0; i < n; i++) {
        html_escape(list[i].ssid, esc, sizeof(esc));
        snprintf(line, sizeof(line),
                 "<label><input type=radio name=s value=\"%s\"%s> %s <span class=m>%s%s</span></label>", esc,
                 i == 0 ? " checked" : "", esc, signal_word(list[i].rssi), list[i].secure ? " &#128274;" : "");
        httpd_resp_sendstr_chunk(req, line);
    }
    httpd_resp_sendstr_chunk(req, FORM_END);
}

/* GET / : the page, whose content follows the state */
static esp_err_t root_get(httpd_req_t *req)
{
    portal_state_t st = connect_req ? PORTAL_CONNECTING : state;   /* a submit not picked up yet */
    char ssid[33], esc[sizeof(ssid) * 6], line[sizeof(esc) + 200];
    portal_target(ssid, sizeof(ssid));
    html_escape(ssid, esc, sizeof(esc));

    send_head(req, rescan_req || st == PORTAL_CONNECTING || st == PORTAL_CONNECTED);
    if (rescan_req) {
        httpd_resp_sendstr_chunk(req, "<p>Scanning for networks&hellip;</p>");
    } else if (st == PORTAL_CONNECTING) {
        snprintf(line, sizeof(line),
                 "<p>Connecting to <b>%s</b>&hellip;</p><p class=m>This can take up to 30 seconds. If this page "
                 "stops updating, look at the device screen.</p>", esc);
        httpd_resp_sendstr_chunk(req, line);
    } else if (st == PORTAL_CONNECTED) {
        snprintf(line, sizeof(line),
                 "<p>Connected to <b>%s</b>. All done!</p><p class=m>This setup network closes in a few seconds "
                 "and your phone goes back to its usual Wi-Fi.</p>", esc);
        httpd_resp_sendstr_chunk(req, line);
    } else {
        if (st == PORTAL_FAILED) {
            snprintf(line, sizeof(line),
                     "<p class=e>Could not join <b>%s</b>. Check the password and try again.</p>", esc);
            httpd_resp_sendstr_chunk(req, line);
        }
        const char *err = form_error;
        if (err) {
            snprintf(line, sizeof(line), "<p class=e>%s</p>", err);
            httpd_resp_sendstr_chunk(req, line);
        }
        send_form(req);
    }
    httpd_resp_sendstr_chunk(req, PAGE_END);
    return httpd_resp_sendstr_chunk(req, NULL);
}

/* Replies "303 See Other" to / (after a POST, so a reload does not resubmit the form) */
static esp_err_t redirect_root(httpd_req_t *req)
{
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, NULL, 0);
}

/* POST /connect : s = network picked from the list, o = typed name (wins if not empty), p = password */
static esp_err_t connect_post(httpd_req_t *req)
{
    char body[BODY_MAX + 1];
    if (req->content_len > BODY_MAX) {
        form_error = "Name or password too long.";
        return redirect_root(req);
    }
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) return ESP_FAIL;   /* connection lost: the server closes the socket */
        got += r;
    }
    body[got] = 0;

    /* One byte larger than allowed, so an over-long value is detected instead of silently cut */
    char picked[34], typed[34], pass[65];
    form_get_field(body, "s", picked, sizeof(picked));
    form_get_field(body, "o", typed, sizeof(typed));
    form_get_field(body, "p", pass, sizeof(pass));
    memset(body, 0, sizeof(body));
    const char *ssid = typed[0] ? typed : picked;
    size_t plen = strlen(pass);

    if (!ssid[0] || strlen(ssid) > 32) {
        form_error = "Pick a network or type its name.";
    } else if (plen && (plen < 8 || plen > 63)) {
        form_error = "Wi-Fi passwords are 8 to 63 characters.";   /* WPA2 passphrase length (IEEE 802.11i) */
    } else if (state == PORTAL_WAITING || state == PORTAL_FAILED) {
        portENTER_CRITICAL(&lock);
        strlcpy(target_ssid, ssid, sizeof(target_ssid));
        strlcpy(pending_pass, pass, sizeof(pending_pass));
        portEXIT_CRITICAL(&lock);
        form_error = NULL;
        connect_req = true;
    }
    memset(pass, 0, sizeof(pass));
    return redirect_root(req);
}

/* GET /rescan : the scan itself runs in the portal task; the page shows "Scanning..." until it is done */
static esp_err_t rescan_get(httpd_req_t *req)
{
    if (state == PORTAL_WAITING || state == PORTAL_FAILED) rescan_req = true;
    return redirect_root(req);
}

/* Every other URL ends here, including the operating systems' connectivity probes: Android
 * /generate_204, Apple /hotspot-detect.html, Windows /connecttest.txt and /ncsi.txt, Firefox
 * /canonical.html. Answering them with a redirect instead of the expected reply (204, "Success",
 * "Microsoft Connect Test", ...) is what makes the phone decide it is behind a captive portal and open
 * the page. The Location is absolute because the probe's Host is the vendor's name (which our DNS also
 * maps to us), and iOS only shows the page if the redirect has a body. */
static esp_err_t not_found(httpd_req_t *req, httpd_err_code_t err)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", portal_uri);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, "<a href=\"/\">Wi-Fi setup</a>");
}

static httpd_handle_t http_start(void)
{
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    /* lwIP has 10 sockets for the whole firmware (radio, FTP, ...). Phones open several connections at
     * once; with LRU purge the oldest idle one is closed instead of refusing the new one. */
    c.max_open_sockets = 4;
    c.lru_purge_enable = true;
    c.max_uri_handlers = 3;
    c.stack_size = 6144;   /* the page builders keep a few escaped names on the stack */
    httpd_handle_t h = NULL;
    if (httpd_start(&h, &c) != ESP_OK) return NULL;
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = root_get},
        {.uri = "/connect", .method = HTTP_POST, .handler = connect_post},
        {.uri = "/rescan", .method = HTTP_GET, .handler = rescan_get},
    };
    for (int i = 0; i < 3; i++) httpd_register_uri_handler(h, &uris[i]);
    httpd_register_err_handler(h, HTTPD_404_NOT_FOUND, not_found);
    return h;
}

/* ---------------- access point and DNS ---------------- */

/* Adds the AP to the running station (AP+STA) and sets up its DHCP server. */
static esp_err_t ap_start(void)
{
    ap_netif = esp_netif_create_default_wifi_ap();
    if (!ap_netif) return ESP_ERR_NO_MEM;

    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.ap.ssid, ap_name, sizeof(cfg.ap.ssid));
    cfg.ap.ssid_len = strlen(ap_name);
    cfg.ap.channel = 1;   /* only used while the station side is idle: a connected station drags the AP to its channel */
    cfg.ap.authmode = WIFI_AUTH_OPEN;
    cfg.ap.max_connection = AP_MAX_CLIENTS;
    cfg.ap.beacon_interval = 100;

    /* AP+STA mode and the AP settings are temporary: keep them out of the driver's NVS copy, so a reset
     * during setup comes back as a plain station. Flash storage is restored at once because net_connect()
     * relies on the driver saving the station credentials. */
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (e == ESP_OK) e = esp_wifi_set_config(WIFI_IF_AP, &cfg);
    esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    if (e != ESP_OK) return e;

    esp_netif_ip_info_t ip;
    esp_netif_get_ip_info(ap_netif, &ip);
    snprintf(ap_ip, sizeof(ap_ip), IPSTR, IP2STR(&ip.ip));
    memcpy(ap_ip4, &ip.ip.addr, 4);   /* addr is in network byte order, i.e. already the wire bytes */
    snprintf(portal_uri, sizeof(portal_uri), "http://%s/", ap_ip);

    /* DHCP: hand out our own address as the DNS server (so every lookup reaches dns_sock), plus the portal
     * address as option 114 (RFC 8910), which recent Android and iOS use to open the page without probing.
     * The netif only comes up when the event task handles WIFI_EVENT_AP_START (which also starts the DHCP
     * server), so wait for that first: otherwise that start could slip in between our stop and the options. */
    for (int i = 0; i < 50 && !esp_netif_is_netif_up(ap_netif); i++) vTaskDelay(pdMS_TO_TICKS(20));
    esp_netif_dhcps_stop(ap_netif);
    esp_netif_dns_info_t dns = {.ip = {.type = ESP_IPADDR_TYPE_V4, .u_addr.ip4 = ip.ip}};
    uint8_t offer_dns = 1;
    e = esp_netif_set_dns_info(ap_netif, ESP_NETIF_DNS_MAIN, &dns);
    if (e == ESP_OK)
        e = esp_netif_dhcps_option(ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer_dns,
                                   sizeof(offer_dns));
    if (e == ESP_OK)
        e = esp_netif_dhcps_option(ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI, portal_uri,
                                   strlen(portal_uri));
    /* Not fatal: phones still find the page through the probes, but lookups may go elsewhere */
    if (e != ESP_OK) ESP_LOGW(TAG, "DHCP options: %s", esp_err_to_name(e));
    e = esp_netif_dhcps_start(ap_netif);
    return e == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED ? ESP_OK : e;
}

/* UDP port 53 on the AP address, with a receive timeout so the portal loop keeps turning */
static int dns_open(void)
{
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) return -1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(53)};
    memcpy(&a.sin_addr.s_addr, ap_ip4, 4);
    struct timeval tv = {.tv_sec = 0, .tv_usec = POLL_MS * 1000};
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0 ||
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        close(s);
        return -1;
    }
    return s;
}

/* ---------------- portal task ---------------- */

/* Scans (blocking, 2-4 s) and publishes the result for the page */
static void rescan(net_ap_t *buf)
{
    int n = net_scan(buf, MAX_APS);
    portENTER_CRITICAL(&lock);
    memcpy(aps, buf, n * sizeof(*buf));
    ap_count = n;
    portEXIT_CRITICAL(&lock);
}

/* Serves DNS and follows the connection attempt until the portal should close. Returns the final state. */
static portal_state_t run(net_ap_t *scan_buf, uint8_t *qbuf, uint8_t *abuf)
{
    int64_t now = esp_timer_get_time();
    int64_t last_seen = now, connect_at = 0, close_at = 0, next_client_poll = 0;
    while (!stop_req) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int n = recvfrom(dns_sock, qbuf, DNS_MAX_PACKET, 0, (struct sockaddr *)&from, &flen);
        if (n > 0) {
            size_t len = dns_build_reply(qbuf, n, ap_ip4, abuf, DNS_MAX_PACKET + DNS_ANSWER_LEN);
            if (len) sendto(dns_sock, abuf, len, 0, (struct sockaddr *)&from, flen);
        } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
            vTaskDelay(pdMS_TO_TICKS(POLL_MS));   /* unexpected socket error: do not spin */
        }
        now = esp_timer_get_time();

        if (connect_req) {
            char ssid[33], pass[64];
            portENTER_CRITICAL(&lock);
            strlcpy(ssid, target_ssid, sizeof(ssid));
            strlcpy(pass, pending_pass, sizeof(pass));
            memset(pending_pass, 0, sizeof(pending_pass));
            connect_req = false;
            portEXIT_CRITICAL(&lock);
            ESP_LOGI(TAG, "phone sent network '%s'", ssid);
            state = net_connect(ssid, pass) == ESP_OK ? PORTAL_CONNECTING : PORTAL_FAILED;
            memset(pass, 0, sizeof(pass));
            connect_at = now;
        }
        if (rescan_req) {
            rescan(scan_buf);
            rescan_req = false;
        }
        if (state == PORTAL_CONNECTING) {
            /* net_connect() raised net_connecting() synchronously, so an older link that has not
             * dropped yet cannot pass for the new one: success needs connected and no attempt pending */
            if (net_connected() && !net_connecting()) {
                ESP_LOGI(TAG, "joined, closing in %d s", (int)(CLOSE_DELAY_US / 1000000));
                state = PORTAL_CONNECTED;
                close_at = now + CLOSE_DELAY_US;
            } else if (!net_connecting() || now - connect_at > CONNECT_TIMEOUT_US) {
                ESP_LOGW(TAG, "could not join");
                state = PORTAL_FAILED;
            }
        }
        if (state == PORTAL_CONNECTED && now >= close_at) return PORTAL_CONNECTED;

        if (now >= next_client_poll) {
            wifi_sta_list_t sta;
            clients = esp_wifi_ap_get_sta_list(&sta) == ESP_OK ? sta.num : 0;
            next_client_poll = now + CLIENT_POLL_US;
        }
        if (clients > 0 || state == PORTAL_CONNECTING) last_seen = now;
        else if (now - last_seen > IDLE_TIMEOUT_US) return PORTAL_TIMEOUT;
    }
    return state == PORTAL_CONNECTED ? PORTAL_CONNECTED : PORTAL_OFF;
}

static void portal_task(void *arg)
{
    portal_state_t end = PORTAL_ERROR;
    net_ap_t *scan_buf = calloc(MAX_APS, sizeof(net_ap_t));
    uint8_t *qbuf = malloc(DNS_MAX_PACKET);
    uint8_t *abuf = malloc(DNS_MAX_PACKET + DNS_ANSWER_LEN);
    net_ap_t *list = calloc(MAX_APS, sizeof(net_ap_t));
    wifi_mode_t mode;
    power_activity(POWER_ACT_PORTAL, true);   /* light sleep would take the AP down with the screen */

    if (!scan_buf || !qbuf || !abuf || !list) goto done;
    if (esp_wifi_get_mode(&mode) != ESP_OK) goto done;   /* Wi-Fi never started */
    portENTER_CRITICAL(&lock);
    aps = list;
    ap_count = 0;
    portEXIT_CRITICAL(&lock);

    /* Scan before the AP exists: a scan hops channels, which would drop a phone already joined */
    rescan(scan_buf);
    if (stop_req) {
        end = PORTAL_OFF;
        goto done;
    }
    esp_err_t e = ap_start();
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "access point: %s", esp_err_to_name(e));
        goto done;
    }
    dns_sock = dns_open();
    http = dns_sock >= 0 ? http_start() : NULL;
    if (!http) {
        ESP_LOGE(TAG, "DNS/HTTP server did not start");
        goto done;
    }
    ESP_LOGI(TAG, "open network '%s', page at %s", ap_name, portal_uri);
    state = PORTAL_WAITING;
    end = run(scan_buf, qbuf, abuf);

done:
    /* Teardown in reverse order: no handler can run after httpd_stop(), so the shared list can go */
    if (http) httpd_stop(http);
    http = NULL;
    if (dns_sock >= 0) close(dns_sock);
    dns_sock = -1;
    if (ap_netif) {
        esp_wifi_set_storage(WIFI_STORAGE_RAM);
        esp_wifi_set_mode(WIFI_MODE_STA);   /* the station link (if any) is kept */
        esp_wifi_set_storage(WIFI_STORAGE_FLASH);
        esp_netif_destroy_default_wifi(ap_netif);
        ap_netif = NULL;
    }
    portENTER_CRITICAL(&lock);
    aps = NULL;
    ap_count = 0;
    memset(pending_pass, 0, sizeof(pending_pass));
    portEXIT_CRITICAL(&lock);
    free(list);
    free(scan_buf);
    free(qbuf);
    free(abuf);
    clients = 0;
    connect_req = rescan_req = false;
    state = end;
    power_activity(POWER_ACT_PORTAL, false);
    ESP_LOGI(TAG, "closed (state %d)", end);
    running = false;
    vTaskDelete(NULL);
}

/* ---------------- public API ---------------- */

esp_err_t portal_start(void)
{
    if (running) return stop_req ? ESP_ERR_INVALID_STATE : ESP_OK;
    stop_req = connect_req = rescan_req = false;
    form_error = NULL;
    clients = 0;
    portENTER_CRITICAL(&lock);
    target_ssid[0] = 0;
    portEXIT_CRITICAL(&lock);
    /* Probe requests from phones flood these tags with warnings about malformed or dropped requests */
    esp_log_level_set("httpd_uri", ESP_LOG_ERROR);
    esp_log_level_set("httpd_txrx", ESP_LOG_ERROR);
    esp_log_level_set("httpd_parse", ESP_LOG_ERROR);
    /* Name the AP now, so the screen can show it while the start-up scan is still running */
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(ap_name, sizeof(ap_name), "mplayer-%02X%02X", mac[4], mac[5]);
    state = PORTAL_STARTING;
    running = true;
    if (xTaskCreate(portal_task, "portal", TASK_STACK, NULL, 5, NULL) != pdPASS) {
        running = false;
        state = PORTAL_ERROR;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void portal_stop(void)
{
    if (running) stop_req = true;
}

bool portal_running(void)
{
    return running;
}

portal_state_t portal_state(void)
{
    return state;
}

const char *portal_ap_name(void)
{
    return ap_name;
}

const char *portal_ap_ip(void)
{
    return ap_ip;
}

int portal_clients(void)
{
    return clients;
}

void portal_target(char *out, size_t outmax)
{
    portENTER_CRITICAL(&lock);
    strlcpy(out, target_ssid, outmax);
    portEXIT_CRITICAL(&lock);
}
