/* Serial debug console. See console.h. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include "driver/usb_serial_jtag.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "audio.h"
#include "bt.h"
#include "console.h"
#include "ftp_server.h"
#include "power.h"
#include "report.h"

/* Set to 0 to leave the console out (the USB port then only carries the log) */
#ifndef DIAG_CONSOLE
#define DIAG_CONSOLE 1
#endif

#if DIAG_CONSOLE

#define LINE_BYTES 160

static const char *TAG = "console";

static void list_sinks(void)
{
    bt_found_t f[BT_MAX_FOUND];
    int n = bt_found(f, BT_MAX_FOUND);
    for (int i = 0; i < n; i++)
        ESP_LOGI(TAG, "%d: %02x:%02x:%02x:%02x:%02x:%02x %d dBm \"%s\"", i, f[i].bda[0], f[i].bda[1], f[i].bda[2],
                 f[i].bda[3], f[i].bda[4], f[i].bda[5], f[i].rssi, f[i].name);
    ESP_LOGI(TAG, "%d sink(s)%s", n, bt_scanning() ? ", scan still running" : "");
}

static void run(char *line)
{
    char *arg = strchr(line, ' ');
    if (arg) *arg++ = '\0';
    else arg = "";
    if (!strcmp(line, "help")) {
        ESP_LOGI(TAG, "bt on|off, scan, list, connect N|ADDR, disconnect, forget, status, play PATH, radio URL, "
                      "stop, pause, resume, next, prev, vol N, alarm, ls DIR, sdread PATH, ftp on|off, power auto|saver|perf, mem");
    } else if (!strcmp(line, "bt")) {
        bt_set_mode(!strcmp(arg, "off") ? BT_MODE_OFF : BT_MODE_ON);
    } else if (!strcmp(line, "scan")) {
        bt_scan();
    } else if (!strcmp(line, "list")) {
        list_sinks();
    } else if (!strcmp(line, "connect")) {
        /* A number from "list", or an address (to try a device the scan filter skipped, e.g. a PC) */
        bt_found_t f[BT_MAX_FOUND];
        int n = bt_found(f, BT_MAX_FOUND), i = atoi(arg);
        unsigned b[6];
        if (sscanf(arg, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6) {
            uint8_t bda[6];
            for (int k = 0; k < 6; k++) bda[k] = (uint8_t)b[k];
            bt_connect(bda);
        } else if (i >= 0 && i < n) {
            bt_connect(f[i].bda);
        } else {
            ESP_LOGW(TAG, "no sink %d", i);
        }
    } else if (!strcmp(line, "disconnect")) {
        bt_disconnect();
    } else if (!strcmp(line, "forget")) {
        bt_forget();
    } else if (!strcmp(line, "status")) {
        char peer[64], saved[64];
        bt_peer_name(peer, sizeof(peer));
        bt_saved_name(saved, sizeof(saved));
        ESP_LOGI(TAG, "bt mode %d state %d peer \"%s\" saved \"%s\" abs volume %d; audio state %d volume %d%%",
                 bt_mode(), bt_state(), peer, saved, bt_volume_absolute(), audio_state(), audio_volume());
    } else if (!strcmp(line, "play")) {
        ESP_LOGI(TAG, "play: %s", esp_err_to_name(audio_play(arg)));
    } else if (!strcmp(line, "radio")) {
        ESP_LOGI(TAG, "radio: %s", esp_err_to_name(audio_play_stream(arg)));
    } else if (!strcmp(line, "stop")) {
        audio_stop();
    } else if (!strcmp(line, "pause") || !strcmp(line, "resume")) {
        audio_pause(!strcmp(line, "pause"));
    } else if (!strcmp(line, "next")) {
        audio_next();
    } else if (!strcmp(line, "prev")) {
        audio_previous();
    } else if (!strcmp(line, "vol")) {
        audio_set_volume(atoi(arg));
    } else if (!strcmp(line, "alarm")) {
        audio_alarm();
    } else if (!strcmp(line, "ls")) {
        DIR *dir = opendir(arg[0] ? arg : "/sdcard");
        struct dirent *e;
        int n = 0;
        while (dir && (e = readdir(dir)) && n++ < 40) ESP_LOGI(TAG, "  %s%s", e->d_name, e->d_type == DT_DIR ? "/" : "");
        if (dir) closedir(dir);
        else ESP_LOGW(TAG, "cannot open %s", arg);
    } else if (!strcmp(line, "sdread")) {
        /* Reads a whole file in 16 KB pieces (an SD card / DMA stress test) and reports the speed */
        FILE *f = fopen(arg, "rb");
        uint8_t *buf = heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (f && buf) {
            int64_t t0 = esp_timer_get_time();
            size_t total = 0, n;
            while ((n = fread(buf, 1, 16384, f)) > 0) total += n;
            int64_t us = esp_timer_get_time() - t0;
            ESP_LOGI(TAG, "sdread: %u bytes in %lld ms%s", (unsigned)total, us / 1000, ferror(f) ? ", READ ERROR" : "");
        } else {
            ESP_LOGW(TAG, "sdread: cannot open %s", arg);
        }
        if (f) fclose(f);
        heap_caps_free(buf);
    } else if (!strcmp(line, "ftp")) {
        /* Same as the FTP screen's switch: saved, and the server runs while Wi-Fi is connected */
        ftp_set_enabled(strcmp(arg, "off") != 0);
        ESP_LOGI(TAG, "ftp %s", ftp_enabled() ? "enabled" : "disabled");
    } else if (!strcmp(line, "power")) {
        /* auto, saver or perf: same as tapping the power mode in Settings */
        power_set_mode(!strcmp(arg, "perf") ? POWER_PERFORMANCE : !strcmp(arg, "saver") ? POWER_SAVER : POWER_AUTO);
        ESP_LOGI(TAG, "power mode %s", power_mode_name(power_mode()));
    } else if (!strcmp(line, "mem")) {
        report_memory("console");
    } else if (line[0]) {
        ESP_LOGW(TAG, "unknown command \"%s\" (try help)", line);
    }
}

static void console_task(void *arg)
{
    static char line[LINE_BYTES];
    size_t len = 0;
    for (;;) {
        uint8_t c;
        if (usb_serial_jtag_read_bytes(&c, 1, portMAX_DELAY) != 1) continue;
        if (c == '\r' || c == '\n') {
            line[len] = '\0';
            if (len) run(line);
            len = 0;
        } else if (len < sizeof(line) - 1) {
            line[len++] = (char)c;
        }
    }
}

void console_start(void)
{
    /* Receive side only: the log keeps going out through the console output as before */
    usb_serial_jtag_driver_config_t cfg = {.tx_buffer_size = 256, .rx_buffer_size = 256};
    esp_err_t err = usb_serial_jtag_driver_install(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "USB serial driver: %s", esp_err_to_name(err));
        return;
    }
    xTaskCreate(console_task, "console", 4096, NULL, 2, NULL);
    ESP_LOGI(TAG, "debug console ready (type help)");
}

#else

void console_start(void)
{
}

#endif
