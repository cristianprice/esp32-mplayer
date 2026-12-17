/* Internet radio stream source. See stream.h.
 *
 * Each stream_start() creates a session: a context with its own ring buffer and download task. Stopping only
 * flags the session; its task notices on its next network read (a few seconds at most), cleans up and frees
 * the session itself. That way switching stations never waits for a slow server, and a new session can start
 * while the old one is still closing.
 *
 * ICY metadata: when asked with "Icy-MetaData: 1", servers send "icy-metaint: N" and then insert a metadata
 * block after every N audio bytes: one length byte (x16) followed by that many bytes of text such as
 * "StreamTitle='Artist - Song';". The blocks must be removed or the decoder would see them as audio. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "stream.h"

#define BUF_BYTES      (192 * 1024)  /* ring buffer: ~12 s of a 128 kbit/s stream */
#define NET_CHUNK      4096          /* bytes read from the socket at a time */
#define META_MAX       512           /* metadata text kept per block; longer blocks are cut (title is first) */
#define TIMEOUT_MS     5000          /* connect / read timeout */
#define MAX_REDIRECTS  5
#define MAX_FAILURES   4             /* connections in a row without audio before giving up */
#define RETRY_MS       1500          /* pause between reconnect attempts */
#define TASK_STACK     6144          /* TLS handshakes need the room */
#define USER_AGENT     "esp32-mplayer/1.0"   /* some servers (SomaFM) refuse requests without a known agent */

static const char *TAG = "stream";

/* Where the parser is inside the ICY-interleaved byte stream */
typedef enum { ICY_AUDIO, ICY_LENGTH, ICY_META } icy_state_t;

typedef struct {
    char url[352];
    StreamBufferHandle_t buf;      /* audio bytes for the reader, PSRAM */
    volatile bool stop;            /* set by stream_stop(): the task ends and frees the session */
    volatile stream_status_t status;
    stream_format_t format;
    bool have_format;              /* format taken from the first successful connection */
    char content_type[48];         /* response headers of the current connection */
    int meta_int;                  /* icy-metaint, 0 = no metadata in this stream */
    icy_state_t icy;
    int audio_left;                /* audio bytes before the next metadata block */
    int meta_left;                 /* metadata bytes still to come in the current block */
    int meta_len;                  /* metadata bytes kept so far */
    char meta[META_MAX + 1];
    char title[128];               /* latest StreamTitle, guarded by lock */
} session_t;

static SemaphoreHandle_t lock;     /* guards `current` and the title of the current session */
static session_t *current;         /* the session readers see; NULL when stopped */
static int live_tasks;             /* download tasks alive (old ones may still be closing), guarded by lock */

/* Wi-Fi modem power save (the station default) lets the radio doze between AP beacons, which delays
 * incoming packets by up to a beacon interval and starves the ring buffer on busy networks. It is turned
 * off while any download task runs and restored when the last one ends. Called with `lock` held. */
static void wifi_power_save(bool on)
{
    esp_err_t err = esp_wifi_set_ps(on ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);
    if (err != ESP_OK) ESP_LOGW(TAG, "esp_wifi_set_ps: %s", esp_err_to_name(err));
}

/* ---------------------------------------------------------------- HTTP response headers */

static esp_err_t http_event(esp_http_client_event_t *evt)
{
    session_t *s = evt->user_data;
    if (evt->event_id != HTTP_EVENT_ON_HEADER) return ESP_OK;
    if (!strcasecmp(evt->header_key, "Content-Type")) {
        strlcpy(s->content_type, evt->header_value, sizeof(s->content_type));
    } else if (!strcasecmp(evt->header_key, "icy-metaint")) {
        s->meta_int = atoi(evt->header_value);   /* atoi skips the leading space some servers leave */
    }
    return ESP_OK;
}

/* Content-Type (or, failing that, the URL extension) -> decoder format. MP3 is the fallback: it is what
 * most stations send and its parser resyncs on its own. */
static stream_format_t pick_format(const char *ctype, const char *url)
{
    const char *probes[] = {ctype, url};
    for (int i = 0; i < 2; i++) {
        const char *p = probes[i];
        if (strcasestr(p, "aac")) return STREAM_FMT_AAC;   /* audio/aac, audio/aacp, audio/x-aac, .aac */
        if (strcasestr(p, "ogg") || strcasestr(p, "opus")) return STREAM_FMT_OGG;
        if (strcasestr(p, "flac")) return STREAM_FMT_FLAC;
        if (strcasestr(p, "mpeg") || strcasestr(p, "mp3")) return STREAM_FMT_MP3;
    }
    return STREAM_FMT_MP3;
}

/* ---------------------------------------------------------------- ICY metadata */

/* Pulls "StreamTitle='...';" out of a finished metadata block. The title may itself contain quotes, so the
 * end is the "';" sequence (or the last quote if a server leaves the semicolon off). */
static void parse_meta(session_t *s)
{
    s->meta[s->meta_len] = 0;
    const char *start = strstr(s->meta, "StreamTitle='");
    if (!start) return;
    start += strlen("StreamTitle='");
    const char *end = strstr(start, "';");
    if (!end) end = strrchr(start, '\'');
    if (!end) end = start + strlen(start);
    xSemaphoreTake(lock, portMAX_DELAY);
    snprintf(s->title, sizeof(s->title), "%.*s", (int)(end - start), start);
    xSemaphoreGive(lock);
    ESP_LOGI(TAG, "title: %s", s->title);
}

/* Appends audio bytes to the ring buffer, waiting for the reader to make room. False if stopped meanwhile. */
static bool push(session_t *s, const uint8_t *p, size_t n)
{
    while (n && !s->stop) {
        size_t sent = xStreamBufferSend(s->buf, p, n, pdMS_TO_TICKS(100));
        p += sent;
        n -= sent;
    }
    return !s->stop;
}

/* Splits a chunk of received bytes into audio (pushed) and metadata (parsed). Returns the number of audio
 * bytes pushed, or -1 if the session was stopped. */
static int feed(session_t *s, const uint8_t *p, size_t n)
{
    if (!s->meta_int) return push(s, p, n) ? (int)n : -1;
    int audio = 0;
    while (n) {
        switch (s->icy) {
        case ICY_AUDIO: {
            size_t take = n < (size_t)s->audio_left ? n : (size_t)s->audio_left;
            if (!push(s, p, take)) return -1;
            audio += take;
            p += take;
            n -= take;
            s->audio_left -= take;
            if (!s->audio_left) s->icy = ICY_LENGTH;
            break;
        }
        case ICY_LENGTH:
            s->meta_left = *p++ * 16;
            n--;
            s->meta_len = 0;
            if (s->meta_left) {
                s->icy = ICY_META;
            } else {   /* empty block: nothing changed */
                s->icy = ICY_AUDIO;
                s->audio_left = s->meta_int;
            }
            break;
        case ICY_META: {
            size_t take = n < (size_t)s->meta_left ? n : (size_t)s->meta_left;
            size_t keep = META_MAX - s->meta_len;
            if (keep > take) keep = take;
            memcpy(s->meta + s->meta_len, p, keep);
            s->meta_len += keep;
            p += take;
            n -= take;
            s->meta_left -= take;
            if (!s->meta_left) {
                parse_meta(s);
                s->icy = ICY_AUDIO;
                s->audio_left = s->meta_int;
            }
            break;
        }
        }
    }
    return audio;
}

/* ---------------------------------------------------------------- download task */

/* One HTTP connection: connect (following redirects), check the response, then copy audio into the ring
 * buffer until the connection drops or the session is stopped. Returns true if any audio arrived. */
static bool session_connect(session_t *s, uint8_t *chunk)
{
    esp_http_client_config_t cfg = {
        .url = s->url,
        .user_agent = USER_AGENT,
        .timeout_ms = TIMEOUT_MS,
        .buffer_size = NET_CHUNK,
        .event_handler = http_event,
        .user_data = s,
        .crt_bundle_attach = esp_crt_bundle_attach,   /* HTTPS against the built-in root certificates */
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;
    esp_http_client_set_header(client, "Icy-MetaData", "1");

    bool got_audio = false;
    int status = 0;
    /* esp_http_client_open() does not follow redirects by itself (only perform() does); stations often
     * redirect to a load-balanced node, so do it here */
    for (int hop = 0; hop <= MAX_REDIRECTS && !s->stop; hop++) {
        s->content_type[0] = 0;
        s->meta_int = 0;
        if (esp_http_client_open(client, 0) != ESP_OK) goto done;
        if (esp_http_client_fetch_headers(client) < 0) goto done;
        status = esp_http_client_get_status_code(client);
        if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) break;
        esp_http_client_set_redirection(client);
        esp_http_client_close(client);
    }
    if (status != 200) {
        ESP_LOGW(TAG, "HTTP %d from %s", status, s->url);
        goto done;
    }
    if (!strncasecmp(s->content_type, "text/", 5)) {
        /* An HTML error page or a playlist (.pls/.m3u) instead of audio: not playable as is */
        ESP_LOGW(TAG, "not an audio stream (%s)", s->content_type);
        goto done;
    }
    if (!s->have_format) {
        s->format = pick_format(s->content_type, s->url);
        s->have_format = true;
    }
    ESP_LOGI(TAG, "connected: %s, metaint %d", s->content_type[0] ? s->content_type : "no type", s->meta_int);
    s->icy = ICY_AUDIO;
    s->audio_left = s->meta_int;
    s->status = STREAM_RUNNING;

    while (!s->stop) {
        int r = esp_http_client_read(client, (char *)chunk, NET_CHUNK);
        if (r == -ESP_ERR_HTTP_EAGAIN) continue;   /* read timeout with the connection still open */
        if (r <= 0) break;                         /* closed by the server, or a network error */
        int audio = feed(s, chunk, r);
        if (audio < 0) break;
        if (audio) got_audio = true;
    }

done:
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return got_audio;
}

static void download_task(void *arg)
{
    session_t *s = arg;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (live_tasks++ == 0) wifi_power_save(false);
    xSemaphoreGive(lock);

    uint8_t *chunk = heap_caps_malloc(NET_CHUNK, MALLOC_CAP_SPIRAM);
    int failures = 0;
    while (chunk && !s->stop) {
        failures = session_connect(s, chunk) ? 0 : failures + 1;
        if (s->stop) break;
        /* Give up once the station keeps failing, or sooner if it never worked at all */
        if (failures >= MAX_FAILURES || (!s->have_format && failures >= 2)) break;
        ESP_LOGW(TAG, "connection lost, retrying (%d)", failures);
        for (int t = 0; t < RETRY_MS / 100 && !s->stop; t++) vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!s->stop) s->status = STREAM_FAILED;
    heap_caps_free(chunk);

    /* No more network traffic from this session: allow modem sleep again if it was the last one */
    xSemaphoreTake(lock, portMAX_DELAY);
    if (--live_tasks == 0) wifi_power_save(true);
    xSemaphoreGive(lock);

    /* Stay around until stream_stop() has detached the session (the reader may still be draining the
     * buffer), then make sure no lock holder is still looking at it, and free everything */
    while (!s->stop) vTaskDelay(pdMS_TO_TICKS(100));
    xSemaphoreTake(lock, portMAX_DELAY);
    xSemaphoreGive(lock);
    vStreamBufferDeleteWithCaps(s->buf);
    heap_caps_free(s);
    vTaskDelete(NULL);
}

/* ---------------------------------------------------------------- public API */

esp_err_t stream_start(const char *url)
{
    if (!lock) lock = xSemaphoreCreateMutex();
    if (!lock) return ESP_ERR_NO_MEM;
    if (strlen(url) >= sizeof(((session_t *)0)->url)) return ESP_ERR_INVALID_ARG;
    stream_stop();
    session_t *s = heap_caps_calloc(1, sizeof(*s), MALLOC_CAP_SPIRAM);
    if (!s) return ESP_ERR_NO_MEM;
    strcpy(s->url, url);
    s->status = STREAM_CONNECTING;
    s->buf = xStreamBufferCreateWithCaps(BUF_BYTES, 1, MALLOC_CAP_SPIRAM);
    if (!s->buf) {
        heap_caps_free(s);
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    current = s;
    xSemaphoreGive(lock);
    /* Core 0: the audio task (decoding) runs on core 1 */
    if (xTaskCreatePinnedToCore(download_task, "stream", TASK_STACK, s, 5, NULL, 0) != pdPASS) {
        xSemaphoreTake(lock, portMAX_DELAY);
        current = NULL;
        xSemaphoreGive(lock);
        vStreamBufferDeleteWithCaps(s->buf);
        heap_caps_free(s);
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "start %s", url);
    return ESP_OK;
}

void stream_stop(void)
{
    if (!lock) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    session_t *s = current;
    current = NULL;
    if (s) s->stop = true;   /* the task frees the session once it notices */
    xSemaphoreGive(lock);
}

stream_status_t stream_status(void)
{
    if (!lock) return STREAM_IDLE;
    xSemaphoreTake(lock, portMAX_DELAY);
    stream_status_t st = current ? current->status : STREAM_IDLE;
    xSemaphoreGive(lock);
    return st;
}

stream_format_t stream_format(void)
{
    if (!lock) return STREAM_FMT_MP3;
    xSemaphoreTake(lock, portMAX_DELAY);
    stream_format_t f = current ? current->format : STREAM_FMT_MP3;
    xSemaphoreGive(lock);
    return f;
}

size_t stream_read(void *buf, size_t n, uint32_t timeout_ms)
{
    if (!lock) return 0;
    /* The lock is not held while waiting, so the UI and the writer are never blocked by a slow read. The
     * session cannot be freed meanwhile: only the caller (the audio task) ever stops it. */
    xSemaphoreTake(lock, portMAX_DELAY);
    session_t *s = current;
    xSemaphoreGive(lock);
    if (!s) return 0;
    return xStreamBufferReceive(s->buf, buf, n, pdMS_TO_TICKS(timeout_ms));
}

size_t stream_buffered(void)
{
    if (!lock) return 0;
    xSemaphoreTake(lock, portMAX_DELAY);
    size_t n = current ? xStreamBufferBytesAvailable(current->buf) : 0;
    xSemaphoreGive(lock);
    return n;
}

size_t stream_capacity(void)
{
    return BUF_BYTES;
}

void stream_title(char *out, size_t n)
{
    if (!n) return;
    out[0] = 0;
    if (!lock) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (current) strlcpy(out, current->title, n);
    xSemaphoreGive(lock);
}
