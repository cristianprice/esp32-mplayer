#pragma once
/*
 * Bluetooth Classic: the player as a Bluetooth speaker (A2DP sink).
 *
 * The device scans for phones (bt_scan) and connects to the one picked from the list (bt_connect); the phone
 * then asks to pair. Phones can also find and connect to "ESP32 MPlayer" themselves while it is waiting.
 * Once connected, the phone plays through the onboard DAC. The phone's audio arrives as SBC,
 * is decoded by Bluedroid into 16-bit PCM and lands in a PSRAM buffer that the audio task plays
 * (audio_play_bt), so the volume knob, mute and power handling work as for files. AVRCP brings the track
 * title/artist and play state from the phone, sends play/pause/next/previous to it, and keeps the
 * phone's volume slider and the knob in sync (absolute volume).
 *
 * The stack is off by default: it blocks light sleep and shares the radio with Wi-Fi. bt_set_mode()
 * switches it on or off (saved, restored at boot). Starting and stopping take a moment, so they run in
 * the module's own task and the call returns at once; bt_state() reports the progress.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define BT_DEVICE_NAME "ESP32 MPlayer"   /* name the phone shows when scanning */

typedef enum {
    BT_MODE_OFF,       /* stack shut down, radio free for Wi-Fi */
    BT_MODE_SPEAKER,   /* A2DP sink: phones connect and play through the device */
} bt_mode_t;

typedef enum {
    BT_STATE_OFF,         /* stack not running */
    BT_STATE_STARTING,    /* bringing the stack up (or down) */
    BT_STATE_WAITING,     /* discoverable, no phone connected */
    BT_STATE_CONNECTING,  /* bt_connect() in progress (includes pairing on the phone) */
    BT_STATE_CONNECTED,   /* a phone is connected, no audio flowing */
    BT_STATE_STREAMING,   /* the phone is sending audio */
    BT_STATE_FAILED,      /* the stack could not be started */
} bt_state_t;

#define BT_MAX_FOUND 12   /* phones kept from one scan */

/* A phone (or computer) seen by the last scan */
typedef struct {
    uint8_t bda[6];   /* Bluetooth address */
    char name[48];    /* "" until the name is known */
    int rssi;         /* signal strength, dBm (0 when unknown) */
} bt_found_t;

/* Remote control commands sent to the connected phone (AVRCP pass-through) */
typedef enum { BT_CMD_PLAY, BT_CMD_PAUSE, BT_CMD_NEXT, BT_CMD_PREVIOUS } bt_cmd_t;

/* Starts the control task and applies the saved mode. Call once at boot, after settings and audio. */
esp_err_t bt_init(void);
/* Switches Bluetooth on or off; saved. Returns at once, the change happens in the background. */
void bt_set_mode(bt_mode_t mode);
bt_mode_t bt_mode(void);
bt_state_t bt_state(void);

/* Name of the connected phone ("" when none or not known yet). */
void bt_peer_name(char *out, size_t n);
/* Track info reported by the phone over AVRCP ("" when unknown). */
void bt_track_info(char *title, size_t title_n, char *artist, size_t artist_n);
/* True if the phone reports that it is playing. */
bool bt_remote_playing(void);
/* Sends a play/pause/next/previous command to the phone; ignored when no phone is connected. */
void bt_remote_command(bt_cmd_t cmd);
/* Searches for nearby phones for about 10 s (only while waiting for a phone). Results replace the last
 * scan's and arrive in the background; read them with bt_found(). */
void bt_scan(void);
/* True while a scan is running. */
bool bt_scanning(void);
/* Copies the phones found so far (at most max) into out; returns how many. */
int bt_found(bt_found_t *out, int max);
/* Connects to a phone from the scan (stops the scan). The phone shows a pairing prompt the first time. */
void bt_connect(const uint8_t bda[6]);
/* True if the last bt_connect() did not succeed (cleared by the next scan or connect). */
bool bt_connect_failed(void);
/* Drops the connection to the phone (it stays paired); the device becomes discoverable again. */
void bt_disconnect(void);

/* ---- for the audio task (audio.c) ---- */

/* True while the phone is streaming audio (A2DP started). */
bool bt_sink_active(void);
/* Format of the phone's audio: sample rate and channel count (16-bit samples). */
unsigned bt_sink_rate(void);
unsigned bt_sink_channels(void);
/* Reads decoded PCM; waits up to timeout_ms for data. Returns the byte count, always whole frames. */
size_t bt_sink_read(void *buf, size_t n, unsigned timeout_ms);
/* Bytes of PCM waiting in the buffer, and the buffer size. */
size_t bt_sink_buffered(void);
size_t bt_sink_capacity(void);
/* Discards everything buffered (stale audio from before playback started). */
void bt_sink_flush(void);
