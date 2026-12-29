#pragma once
/*
 * Bluetooth Classic: the player sends its audio to Bluetooth headphones or a speaker (A2DP source).
 *
 * The device scans for audio sinks (bt_scan) and connects to the one picked from the list (bt_connect);
 * pairing needs no PIN on either side (Secure Simple Pairing "just works", or the fixed PIN 0000 for old
 * devices). The last sink is remembered and reconnected when Bluetooth starts and after the link drops;
 * headphones that reconnect by themselves are accepted too. While a sink is connected and its audio stream
 * runs, everything the player plays (files, radio, the timer alarm) goes to it instead of the DAC
 * (audio/output.c); when it disconnects, playback continues on the DAC.
 *
 * Audio path: the audio task resamples its PCM to 44.1 kHz stereo and queues it in a PSRAM buffer
 * (bt_audio_write); Bluedroid's A2DP source task pulls PCM from it every few ms, encodes SBC and sends it.
 * That pull never waits: if the buffer runs short the sink gets silence and an underrun is counted.
 *
 * AVRCP: the knob volume is sent to the sink as absolute volume when it supports it (the PCM then stays at
 * full scale), and volume changes made on the headphones come back to the knob level. The headphones' play,
 * pause, next and previous buttons control the player.
 *
 * The stack is off by default: it blocks light sleep and shares the radio with Wi-Fi. bt_set_mode()
 * switches it on or off (saved, restored at boot). Starting and stopping take a moment, so they run in
 * the module's own task and the call returns at once; bt_state() reports the progress.
 *
 * Diagnostics: with BT_DIAG set (bt.c) state changes are logged and, while connected, a line of counters
 * every 5 s (frames sent, underruns, buffer fill, PCM rate, A2DP packets).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define BT_DEVICE_NAME "ESP32 MPlayer"   /* name shown by other devices */
#define BT_SAMPLE_RATE 44100             /* PCM rate fed to the SBC encoder (stereo, 16-bit) */

typedef enum {
    BT_MODE_OFF,   /* stack shut down, radio free for Wi-Fi */
    BT_MODE_ON,    /* A2DP source: plays to headphones/speakers */
} bt_mode_t;

typedef enum {
    BT_STATE_OFF,         /* stack not running */
    BT_STATE_STARTING,    /* bringing the stack up (or down) */
    BT_STATE_WAITING,     /* running, no sink connected */
    BT_STATE_CONNECTING,  /* connecting to a sink (picked from the list, or reconnecting to the last one) */
    BT_STATE_CONNECTED,   /* a sink is connected, its audio stream is being started */
    BT_STATE_STREAMING,   /* the audio stream runs: the player's output goes to the sink */
    BT_STATE_FAILED,      /* the stack could not be started */
} bt_state_t;

#define BT_MAX_FOUND 12   /* sinks kept from one scan */

/* An audio sink (headphones, speaker, car kit ...) seen by the last scan */
typedef struct {
    uint8_t bda[6];   /* Bluetooth address */
    char name[48];    /* "" until the name is known */
    int rssi;         /* signal strength, dBm (0 when unknown) */
} bt_found_t;

/* Starts the control task and applies the saved mode. Call once at boot, after settings and audio. */
esp_err_t bt_init(void);
/* Switches Bluetooth on or off; saved. Returns at once, the change happens in the background. */
void bt_set_mode(bt_mode_t mode);
bt_mode_t bt_mode(void);
bt_state_t bt_state(void);

/* Name of the connected sink, or of the one being connected ("" when none or not known yet). */
void bt_peer_name(char *out, size_t n);
/* Name of the remembered sink ("" when there is none). */
void bt_saved_name(char *out, size_t n);
/* True while trying to reconnect to the remembered sink on our own (not a connect picked from the list). */
bool bt_reconnecting(void);
/* True if the connected sink takes the volume over AVRCP (absolute volume). */
bool bt_volume_absolute(void);

/* Searches for nearby headphones and speakers for about 10 s (only while no sink is connected). Results
 * replace the last scan's and arrive in the background; read them with bt_found(). */
void bt_scan(void);
/* True while a scan is running. */
bool bt_scanning(void);
/* Copies the sinks found so far (at most max) into out; returns how many. */
int bt_found(bt_found_t *out, int max);
/* Connects to a sink from the scan (stops the scan); pairs the first time. */
void bt_connect(const uint8_t bda[6]);
/* True if the last connect did not succeed (cleared by the next scan or connect). */
bool bt_connect_failed(void);
/* Drops the connection; the sink stays paired and remembered but is not reconnected automatically until
 * Bluetooth is switched off and on again (or it is picked from the list). */
void bt_disconnect(void);
/* Disconnects, removes the pairing and forgets the sink (no more automatic reconnects). */
void bt_forget(void);

/* ---- for the audio output (audio/output.c) ---- */

/* True while the sink's audio stream runs: PCM written now will be heard on it. */
bool bt_audio_ready(void);
/* Queues up to `frames` 44.1 kHz stereo frames, waiting up to timeout_ms for room. Returns the frames taken. */
size_t bt_audio_write(const int16_t *pcm, size_t frames, unsigned timeout_ms);
/* Drops everything queued (stop, skip): the sink hears the new audio right away. */
void bt_audio_flush(void);
/* While held, the sink gets silence and the queued audio waits (pause). */
void bt_audio_hold(bool hold);
/* Bytes queued, and the buffer size. */
size_t bt_audio_queued(void);
size_t bt_audio_capacity(void);
