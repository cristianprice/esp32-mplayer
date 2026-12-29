/* FTP server on lwIP sockets. See ftp_server.h.
 *
 * Structure: one "listener" task accepts control connections and starts one "client" task per connection.
 * Each client task reads command lines, answers them, and opens a separate data connection (passive or
 * active) for listings and file transfers. Large transfer buffers live in PSRAM.
 *
 * On/off: the user's choice is saved in settings (ftp_enabled). The server itself runs only while that choice
 * is on AND Wi-Fi has an IP address. All start/stop decisions are made in one place, reconcile(), which runs
 * in the esp_timer task; Wi-Fi events and the UI only schedule it. That keeps ftp_start()/ftp_stop() from
 * racing each other and lets a start that comes too soon after a stop simply retry.
 *
 * Sharing the SD card with the player: FATFS serialises calls per volume (FF_FS_REENTRANT) but, by itself,
 * would let us delete or overwrite a file the player is reading. DELE/RNFR/STOR first ask the busy-file
 * registry (storage/file_busy.h) and answer 450 (RFC 959: "file unavailable, e.g. busy"); FatFs's lock table
 * (CONFIG_FATFS_FS_LOCK) backs that up and shows up here as EACCES, also mapped to 450. Card I/O is done in
 * SD_CHUNK pieces and the FTP tasks run below the audio (6) and video (4) tasks, so a big upload releases
 * the volume mutex often and playback gets the card back between pieces. */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "lwip/sockets.h"
#include "ftp_server.h"
#include "file_busy.h"
#include "net.h"
#include "power.h"
#include "settings.h"

static const char *TAG = "ftp";

#define ROOT          "/sdcard"        /* real folder that is the FTP root */
#define PORT          21
#define XFER_BUF      (32 * 1024)      /* per-client transfer buffer, allocated in PSRAM */
#define SD_CHUNK      (8 * 1024)       /* bytes per fread/fwrite: one card call holds the FATFS volume mutex,
                                        * and the audio reader has only ~33 ms of I2S buffer to wait it out */
#define TASK_PRIO     3                /* below video (4) and audio (6): network transfers yield to playback */
#define IDLE_TIMEOUT_S 300             /* a control connection with no commands for this long is closed */
#define DATA_TIMEOUT_S 15              /* waiting for the client to open/accept the data connection */
#define RETRY_US      (300 * 1000)     /* reconcile() retry while a previous instance is still shutting down */
#define PATH_MAX_LEN  256
/* Task stacks live in PSRAM (xTaskCreateWithCaps): internal RAM is the scarce resource with radio + Bluetooth,
 * and these tasks only use sockets and the SD card (never SPI flash or NVS, which need an internal stack). */
#define STACK_CAPS    (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

static volatile bool running;          /* server on/off, polled by all tasks */
static int listen_fd = -1;
static atomic_int n_clients;           /* active client tasks (listener increments, clients decrement) */
static TaskHandle_t listener_task;
static esp_timer_handle_t reconcile_timer;

/* State of one control connection */
typedef struct {
    int ctrl;                          /* control socket */
    char cwd[PATH_MAX_LEN];            /* current folder as the client sees it, always starts with '/' */
    char rename_from[PATH_MAX_LEN + 16]; /* real path remembered by RNFR for the following RNTO */
    int pasv_fd;                       /* listening socket created by PASV, or -1 */
    struct sockaddr_in port_addr;      /* address given by PORT (active mode) */
    bool has_port;
    uint8_t *buf;                      /* transfer buffer (PSRAM) */
} client_t;

/* ---------------------------------------------------------------- helpers */

/* Sends a one-line reply such as "226 Done" followed by CRLF */
static void reply(client_t *c, const char *fmt, ...)
{
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(line) - 3) n = sizeof(line) - 3;   /* truncated by vsnprintf */
    line[n++] = '\r';
    line[n++] = '\n';
    send(c->ctrl, line, n, 0);
}

/* Turns a path from the client (absolute or relative to cwd) into
 *  - virt: normalised path as seen by the client ("/music/a.mp3"), never above the root
 *  - real: the same path on the SD card ("/sdcard/music/a.mp3")
 * ".." segments cannot escape the root, which keeps clients inside the SD card. */
static void resolve(const client_t *c, const char *arg, char *virt, char *real)
{
    char tmp[PATH_MAX_LEN * 2];
    if (arg[0] == '/') snprintf(tmp, sizeof(tmp), "%s", arg);
    else snprintf(tmp, sizeof(tmp), "%s/%s", c->cwd, arg);

    /* Split on '/' and rebuild, handling "." and ".." */
    char *segs[32];
    int n = 0;
    char *save, *tok = strtok_r(tmp, "/", &save);
    while (tok) {
        if (!strcmp(tok, "..")) {
            if (n) n--;                    /* go up, but never above the root */
        } else if (strcmp(tok, ".") && n < 32) {
            segs[n++] = tok;
        }
        tok = strtok_r(NULL, "/", &save);
    }
    virt[0] = 0;
    size_t len = 0;
    for (int i = 0; i < n; i++) len += snprintf(virt + len, PATH_MAX_LEN - len, "/%s", segs[i]);
    if (!virt[0]) strcpy(virt, "/");
    snprintf(real, PATH_MAX_LEN + 16, "%s%s", ROOT, strcmp(virt, "/") ? virt : "");
}

/* Reads one command line (up to CRLF) from the control connection.
 * Returns the length, or -1 if the client left, timed out, or the server is stopping. */
static int read_line(client_t *c, char *out, int max)
{
    int n = 0, idle = 0;
    while (running) {
        char ch;
        int r = recv(c->ctrl, &ch, 1, 0);   /* socket has a 1 s receive timeout, see client_task */
        if (r == 1) {
            idle = 0;
            if (ch == '\n') {
                while (n && out[n - 1] == '\r') n--;
                out[n] = 0;
                return n;
            }
            if (n < max - 1) out[n++] = ch;
        } else if (r == 0) {
            return -1;                      /* closed by client */
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (++idle >= IDLE_TIMEOUT_S) return -1;
        } else {
            return -1;
        }
    }
    return -1;
}

/* ------------------------------------------------------- data connection */

static void close_pasv(client_t *c)
{
    if (c->pasv_fd >= 0) close(c->pasv_fd);
    c->pasv_fd = -1;
}

/* Opens the data connection for the next transfer: accepts on the PASV socket, or connects to the PORT
 * address. Returns the data socket or -1 (the caller then sends the error reply). */
static int data_open(client_t *c)
{
    int fd = -1;
    struct timeval tv = {.tv_sec = DATA_TIMEOUT_S};
    if (c->pasv_fd >= 0) {
        setsockopt(c->pasv_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));   /* limits accept() */
        fd = accept(c->pasv_fd, NULL, NULL);
        close_pasv(c);
    } else if (c->has_port) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            if (connect(fd, (struct sockaddr *)&c->port_addr, sizeof(c->port_addr)) < 0) {
                close(fd);
                fd = -1;
            }
        }
        c->has_port = false;
    }
    if (fd >= 0) {
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    return fd;
}

/* Sends a whole buffer over a socket; false on error */
static bool send_all(int fd, const void *data, size_t len)
{
    const uint8_t *p = data;
    while (len) {
        int w = send(fd, p, len, 0);
        if (w <= 0) return false;
        p += w;
        len -= w;
    }
    return true;
}

/* ------------------------------------------------------------- commands */

/* PASV: open a listening socket on a free port and tell the client where to connect */
static void cmd_pasv(client_t *c)
{
    close_pasv(c);
    c->has_port = false;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_ANY), .sin_port = 0};
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 1) < 0) {
        if (fd >= 0) close(fd);
        reply(c, "425 Cannot open passive port");
        return;
    }
    socklen_t l = sizeof(a);
    getsockname(fd, (struct sockaddr *)&a, &l);          /* the port the stack picked */
    struct sockaddr_in me;
    l = sizeof(me);
    getsockname(c->ctrl, (struct sockaddr *)&me, &l);    /* our own address on the network the client uses */
    uint32_t ip = ntohl(me.sin_addr.s_addr);
    uint16_t port = ntohs(a.sin_port);
    c->pasv_fd = fd;
    reply(c, "227 Entering Passive Mode (%u,%u,%u,%u,%u,%u)", (unsigned)(ip >> 24) & 255, (unsigned)(ip >> 16) & 255,
          (unsigned)(ip >> 8) & 255, (unsigned)ip & 255, port >> 8, port & 255);
}

/* PORT h1,h2,h3,h4,p1,p2: active mode. Only the client's own address is accepted, so the server can't
 * be tricked into connecting to a third machine. */
static void cmd_port(client_t *c, const char *arg)
{
    unsigned h1, h2, h3, h4, p1, p2;
    if (sscanf(arg, "%u,%u,%u,%u,%u,%u", &h1, &h2, &h3, &h4, &p1, &p2) != 6) {
        reply(c, "501 Bad PORT argument");
        return;
    }
    struct sockaddr_in peer;
    socklen_t l = sizeof(peer);
    getpeername(c->ctrl, (struct sockaddr *)&peer, &l);
    uint32_t ip = (h1 << 24) | (h2 << 16) | (h3 << 8) | h4;
    if (htonl(ip) != peer.sin_addr.s_addr) {
        reply(c, "501 PORT address must match the client");
        return;
    }
    close_pasv(c);
    c->port_addr = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(ip),
                                        .sin_port = htons((p1 << 8) | p2)};
    c->has_port = true;
    reply(c, "200 PORT ok");
}

/* LIST / NLST: send a directory listing over the data connection.
 * The format imitates "ls -l" because virtually all FTP clients parse that. */
static void cmd_list(client_t *c, const char *arg, bool names_only)
{
    char virt[PATH_MAX_LEN], real[PATH_MAX_LEN + 16];
    while (*arg == '-') {                  /* ignore options such as "-a" that clients like to send */
        while (*arg && *arg != ' ') arg++;
        while (*arg == ' ') arg++;
    }
    resolve(c, arg, virt, real);
    DIR *d = opendir(real);
    if (!d) {
        reply(c, "550 No such folder");
        return;
    }
    reply(c, "150 Here comes the listing");
    int fd = data_open(c);
    if (fd < 0) {
        closedir(d);
        reply(c, "425 Cannot open data connection");
        return;
    }
    struct dirent *de;
    bool ok = true;
    while (ok && (de = readdir(d))) {
        char line[PATH_MAX_LEN + 96], full[PATH_MAX_LEN * 2 + 16];
        if (names_only) {
            snprintf(line, sizeof(line), "%s\r\n", de->d_name);
        } else {
            struct stat st = {0};
            snprintf(full, sizeof(full), "%s/%s", real, de->d_name);
            stat(full, &st);
            char when[20];
            struct tm tm;
            time_t t = st.st_mtime;
            localtime_r(&t, &tm);
            strftime(when, sizeof(when), "%b %d %H:%M", &tm);
            snprintf(line, sizeof(line), "%s 1 ftp ftp %lu %s %s\r\n", S_ISDIR(st.st_mode) ? "drwxrwxrwx" : "-rw-rw-rw-",
                     (unsigned long)st.st_size, when, de->d_name);
        }
        ok = send_all(fd, line, strlen(line));
    }
    closedir(d);
    close(fd);
    reply(c, ok ? "226 Listing done" : "426 Transfer aborted");
}

/* RETR: send a file to the client */
static void cmd_retr(client_t *c, const char *arg)
{
    char virt[PATH_MAX_LEN], real[PATH_MAX_LEN + 16];
    resolve(c, arg, virt, real);
    FILE *f = fopen(real, "rb");
    if (!f) {
        reply(c, "550 Cannot open file");
        return;
    }
    reply(c, "150 Sending file");
    int fd = data_open(c);
    if (fd < 0) {
        fclose(f);
        reply(c, "425 Cannot open data connection");
        return;
    }
    bool ok = true;
    size_t n;
    while (ok && running && (n = fread(c->buf, 1, SD_CHUNK, f)) > 0) ok = send_all(fd, c->buf, n);
    if (!running || ferror(f)) ok = false;
    fclose(f);
    close(fd);
    reply(c, ok ? "226 Transfer complete" : "426 Transfer aborted");
}

/* Answers a failed delete/rename/create. FatFs reports a file locked by another open handle (FS_LOCK) as
 * EACCES, the same errno as a read-only file, so 450 ("try again later") covers both honestly. */
static void reply_failed(client_t *c, const char *msg550)
{
    if (errno == EACCES) reply(c, "450 File is in use (or read-only)");
    else reply(c, "%s", msg550);
}

/* True (and the 450 reply already sent) if the player has this file open. Checked before any command that
 * would free the file's clusters while it is being read. */
static bool refuse_busy(client_t *c, const char *real)
{
    if (!storage_file_busy(real)) return false;
    reply(c, "450 File is in use by the player");
    return true;
}

/* Writes n bytes in SD_CHUNK pieces, so each FATFS call (which holds the volume mutex) stays short */
static bool write_chunked(FILE *f, const uint8_t *p, size_t n)
{
    while (n) {
        size_t k = n < SD_CHUNK ? n : SD_CHUNK;
        if (fwrite(p, 1, k, f) != k) return false;
        p += k;
        n -= k;
    }
    return true;
}

/* STOR: receive a file from the client and write it to the card */
static void cmd_stor(client_t *c, const char *arg)
{
    char virt[PATH_MAX_LEN], real[PATH_MAX_LEN + 16];
    resolve(c, arg, virt, real);
    if (refuse_busy(c, real)) return;   /* must come before fopen: "wb" truncates the file immediately */
    FILE *f = fopen(real, "wb");
    if (!f) {
        reply_failed(c, "550 Cannot create file");
        return;
    }
    reply(c, "150 Ready to receive");
    int fd = data_open(c);
    if (fd < 0) {
        fclose(f);
        unlink(real);
        reply(c, "425 Cannot open data connection");
        return;
    }
    bool ok = true;
    int n = 0;
    while (running && (n = recv(fd, c->buf, XFER_BUF, 0)) > 0) {
        if (!write_chunked(f, c->buf, n)) {   /* card full or write error */
            ok = false;
            break;
        }
    }
    /* Only a clean close by the client (recv() == 0) while the server is still on means "complete". A stop
     * (Wi-Fi lost, user switched off), a timeout or a reset leaves a truncated file, which is removed. */
    if (!running || n != 0) ok = false;
    if (fclose(f) != 0) ok = false;     /* the last buffered bytes are written here */
    close(fd);
    if (!ok) unlink(real);              /* do not leave a half-written file behind */
    reply(c, ok ? "226 Transfer complete" : "451 Transfer failed");
}

/* Dispatches one command line */
static bool handle(client_t *c, char *line)
{
    char *arg = strchr(line, ' ');
    if (arg) *arg++ = 0;
    else arg = line + strlen(line);
    for (char *p = line; *p; p++) *p = toupper((unsigned char)*p);   /* commands are case-insensitive */

    char virt[PATH_MAX_LEN], real[PATH_MAX_LEN + 16];
    struct stat st;

    if (!strcmp(line, "USER")) reply(c, "230 Anonymous access, no password needed");
    else if (!strcmp(line, "PASS")) reply(c, "230 Logged in");
    else if (!strcmp(line, "SYST")) reply(c, "215 UNIX Type: L8");
    else if (!strcmp(line, "FEAT")) reply(c, "211-Features:\r\n SIZE\r\n211 End");
    else if (!strcmp(line, "OPTS")) reply(c, "200 OK");
    else if (!strcmp(line, "NOOP")) reply(c, "200 OK");
    else if (!strcmp(line, "TYPE") || !strcmp(line, "MODE") || !strcmp(line, "STRU")) reply(c, "200 OK");   /* always binary stream */
    else if (!strcmp(line, "PWD") || !strcmp(line, "XPWD")) reply(c, "257 \"%s\" is the current folder", c->cwd);
    else if (!strcmp(line, "CWD") || !strcmp(line, "CDUP")) {
        resolve(c, !strcmp(line, "CDUP") ? ".." : arg, virt, real);
        if (stat(real, &st) == 0 && S_ISDIR(st.st_mode)) {
            strlcpy(c->cwd, virt, sizeof(c->cwd));
            reply(c, "250 Folder changed");
        } else {
            reply(c, "550 No such folder");
        }
    }
    else if (!strcmp(line, "PASV")) cmd_pasv(c);
    else if (!strcmp(line, "PORT")) cmd_port(c, arg);
    else if (!strcmp(line, "LIST")) cmd_list(c, arg, false);
    else if (!strcmp(line, "NLST")) cmd_list(c, arg, true);
    else if (!strcmp(line, "RETR")) cmd_retr(c, arg);
    else if (!strcmp(line, "STOR")) cmd_stor(c, arg);
    else if (!strcmp(line, "SIZE")) {
        resolve(c, arg, virt, real);
        if (stat(real, &st) == 0 && !S_ISDIR(st.st_mode)) reply(c, "213 %lu", (unsigned long)st.st_size);
        else reply(c, "550 No such file");
    }
    else if (!strcmp(line, "DELE")) {
        resolve(c, arg, virt, real);
        if (refuse_busy(c, real)) return true;
        if (unlink(real) == 0) reply(c, "250 Deleted");
        else reply_failed(c, "550 Cannot delete");
    }
    else if (!strcmp(line, "MKD") || !strcmp(line, "XMKD")) {
        resolve(c, arg, virt, real);
        if (mkdir(real, 0777) == 0) reply(c, "257 \"%s\" created", virt);
        else reply(c, "550 Cannot create folder");
    }
    else if (!strcmp(line, "RMD") || !strcmp(line, "XRMD")) {
        resolve(c, arg, virt, real);
        reply(c, rmdir(real) == 0 ? "250 Folder removed" : "550 Cannot remove folder (not empty?)");
    }
    else if (!strcmp(line, "RNFR")) {
        resolve(c, arg, virt, real);
        c->rename_from[0] = 0;
        /* A rename would not corrupt the reader, but the player's queue still refers to the old name */
        if (refuse_busy(c, real)) return true;
        if (stat(real, &st) == 0) {
            strlcpy(c->rename_from, real, sizeof(c->rename_from));
            reply(c, "350 Ready for RNTO");
        } else {
            reply(c, "550 No such file");
        }
    }
    else if (!strcmp(line, "RNTO")) {
        resolve(c, arg, virt, real);
        if (!c->rename_from[0]) {
            reply(c, "503 RNFR first");   /* RFC 959: bad sequence of commands */
        } else if (storage_file_busy(c->rename_from)) {
            reply(c, "450 File is in use by the player");   /* it was opened between RNFR and RNTO */
        } else if (rename(c->rename_from, real) == 0) {
            reply(c, "250 Renamed");
        } else {
            reply_failed(c, "550 Rename failed");
        }
        c->rename_from[0] = 0;
    }
    else if (!strcmp(line, "QUIT")) {
        reply(c, "221 Goodbye");
        return false;   /* end the session */
    }
    else reply(c, "502 Command not implemented");
    return true;
}

/* One task per connected client */
static void client_task(void *arg)
{
    client_t c = {.ctrl = (int)(intptr_t)arg, .pasv_fd = -1};
    strcpy(c.cwd, "/");
    /* Big transfer buffer in PSRAM: internal RAM is scarce and the buffer is not DMA-critical */
    c.buf = heap_caps_malloc(XFER_BUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    /* Full speed and no light sleep only while a client is connected: an idle server just waits in accept(),
     * and Wi-Fi keeps the connection (and wakes the chip for a new client) in light sleep too. Reference
     * counted, so sessions ending in any order and Wi-Fi scans cannot clear another session's hold. */
    power_activity_hold(POWER_ACT_FTP, true);
    struct timeval tv = {.tv_sec = 1};   /* recv wakes up every second so we can notice a server stop */
    setsockopt(c.ctrl, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (c.buf) {
        reply(&c, "220 ESP32-S31 media player FTP ready");
        char line[PATH_MAX_LEN + 32];
        while (read_line(&c, line, sizeof(line)) >= 0)
            if (!handle(&c, line)) break;
    } else {
        reply(&c, "421 Out of memory");
    }
    close_pasv(&c);
    close(c.ctrl);
    heap_caps_free(c.buf);
    power_activity_hold(POWER_ACT_FTP, false);
    atomic_fetch_sub(&n_clients, 1);
    vTaskDeleteWithCaps(NULL);   /* created WithCaps: frees the PSRAM stack */
}

/* Accepts new control connections until the server is stopped */
static void listener(void *arg)
{
    while (running) {
        struct timeval tv = {.tv_sec = 1};   /* wake up regularly to check 'running' */
        setsockopt(listen_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        int fd = accept(listen_fd, NULL, NULL);
        if (fd < 0) continue;
        if (atomic_load(&n_clients) >= FTP_MAX_CLIENTS) {
            send(fd, "421 Too many connections\r\n", 26, 0);
            close(fd);
            continue;
        }
        atomic_fetch_add(&n_clients, 1);
        if (xTaskCreateWithCaps(client_task, "ftp_client", 6144, (void *)(intptr_t)fd, TASK_PRIO, NULL, STACK_CAPS) !=
            pdPASS) {
            atomic_fetch_sub(&n_clients, 1);
            close(fd);
        }
    }
    close(listen_fd);
    listen_fd = -1;
    listener_task = NULL;
    vTaskDeleteWithCaps(NULL);
}

/* ------------------------------------------------------------ public API */

esp_err_t ftp_start(void)
{
    if (running) return ESP_OK;
    if (listener_task) return ESP_ERR_INVALID_STATE;   /* previous instance is still shutting down (up to ~1 s) */
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return ESP_FAIL;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));   /* allow quick restart after a stop */
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_ANY), .sin_port = htons(PORT)};
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 2) < 0) {
        ESP_LOGE(TAG, "bind/listen failed: errno %d", errno);
        close(fd);
        return ESP_FAIL;
    }
    listen_fd = fd;
    running = true;
    if (xTaskCreateWithCaps(listener, "ftp_listen", 4096, NULL, TASK_PRIO, &listener_task, STACK_CAPS) != pdPASS) {
        running = false;
        listener_task = NULL;
        close(fd);
        listen_fd = -1;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "FTP server started on port %d", PORT);
    return ESP_OK;
}

void ftp_stop(void)
{
    if (!running) return;
    running = false;   /* the listener and client tasks notice within about a second and clean up */
    ESP_LOGI(TAG, "FTP server stopping");
}

bool ftp_running(void)
{
    return running;
}

/* The one place that starts or stops the server: runs in the esp_timer task, so calls never overlap.
 * Wanted = saved setting on AND Wi-Fi has an IP. */
static void reconcile(void *arg)
{
    bool want = settings_get()->ftp_enabled && net_ip()[0];
    if (want && !running) {
        esp_err_t e = ftp_start();
        /* INVALID_STATE: the previous listener is still closing (up to ~1 s). Other errors (port busy, out of
         * memory) are retried too, slowly enough not to spin. */
        if (e != ESP_OK) esp_timer_start_once(reconcile_timer, e == ESP_ERR_INVALID_STATE ? RETRY_US : 5 * RETRY_US);
    } else if (!want && running) {
        ftp_stop();
    }
}

/* Asks reconcile() to run soon. Failing because a run is already pending is fine: that run sees the new state. */
static void schedule(void)
{
    if (reconcile_timer) esp_timer_start_once(reconcile_timer, 1000);
}

/* Wi-Fi got an address or lost the network (runs in the default event loop task) */
static void on_net_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    schedule();
}

esp_err_t ftp_init(void)
{
    const esp_timer_create_args_t ta = {.callback = reconcile, .name = "ftp_reconcile"};
    esp_err_t e = esp_timer_create(&ta, &reconcile_timer);
    if (e == ESP_OK) e = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_net_event, NULL);
    if (e == ESP_OK) e = esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_net_event, NULL);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "init failed: %s", esp_err_to_name(e));
        return e;
    }
    schedule();   /* Wi-Fi may already be connected, and the saved setting may be on */
    return ESP_OK;
}

void ftp_set_enabled(bool on)
{
    settings_set_ftp_enabled(on);
    schedule();
}

bool ftp_enabled(void)
{
    return settings_get()->ftp_enabled;
}
