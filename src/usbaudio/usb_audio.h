#pragma once
/*
 * USB sound card: with the USB-C cable plugged in "notch up" (the ESP32-S31's USB-OTG port; "notch down" is
 * the USB-Serial/JTAG port used for flashing, which this module never touches), the PC sees a USB Audio
 * Class 2.0 speaker named "ESP32 Media Player" (16-bit stereo, 44.1 or 48 kHz) with volume and mute.
 *
 *  - When the PC starts streaming, usb_audio asks the audio engine to play the USB source (audio_play_usb()),
 *    which replaces local playback or radio like any new track. The audio task then pulls the samples with
 *    usb_audio_read() and plays them through output.c, so they go to the DAC or the Bluetooth headphones.
 *  - The PC's volume and mute are the device's: a volume change on the PC sets audio_set_volume(); a knob turn
 *    (or the headphones' own volume) is reported back to the PC through the UAC2 interrupt endpoint, so the
 *    PC's slider follows (on hosts that support it; the device side works either way).
 *  - Media keys: the device is also a HID consumer-control device ("ESP32 Media Player Controls"), so the USB
 *    audio screen's previous / play-pause / next buttons control the PC's player (usb_audio_media_key()). No
 *    volume keys: the volume is already shared through the audio class, they would apply twice.
 *
 * Tasks: one TinyUSB task (core 0, PSRAM stack: it never writes flash) runs the USB stack and the volume
 * sync; the USB interrupt copies each audio packet into a PSRAM drift FIFO (uac_core.h); the audio task reads
 * it. Off by default (Settings): while enabled the USB PHY is powered and light sleep is blocked.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    USB_AUDIO_OFF,         /* disabled in Settings */
    USB_AUDIO_WAITING,     /* enabled, no PC (cable unplugged, other orientation, or not enumerated yet) */
    USB_AUDIO_CONNECTED,   /* the PC has configured the device; nothing is streaming */
    USB_AUDIO_STREAMING,   /* the PC is sending audio */
} usb_audio_status_t;

/* At boot, after audio_init() and settings_init(): starts the USB device if it was left enabled. */
esp_err_t usb_audio_init(void);
/* Settings switch: saves the choice; on starts the USB device (first time: allocates its task and FIFO),
 * off disconnects from the PC. Call from the UI task. */
esp_err_t usb_audio_set_enabled(bool on);
/* True while the Settings switch is on (the device is offered to the PC). */
bool usb_audio_enabled(void);
/* Connection state, for the UI. Any task. */
usb_audio_status_t usb_audio_status(void);
/* Sample rate the PC selected, Hz. */
unsigned usb_audio_rate(void);
/* Muted from the PC. */
bool usb_audio_muted(void);

/* ---- For the audio task (play_usb() in audio.c) ---- */
/* Starts (true) or stops (false) taking samples into the FIFO. Starting empties it and waits for the prefill. */
void usb_audio_consume(bool on);
/* Fills out with exactly `frames` 16-bit stereo frames at usb_audio_rate() (silence where none arrived),
 * corrected for the clock drift between PC and device. Returns the frames of real audio. */
size_t usb_audio_read(int16_t *out, size_t frames);
/* False once the PC has stopped streaming (closed the stream, suspended, unplugged, or sent nothing for 1 s). */
bool usb_audio_stream_alive(void);

/* ---- Media keys to the PC (usb_media_keys.c) ---- */
typedef enum {
    USB_MEDIA_PLAY_PAUSE,
    USB_MEDIA_NEXT,
    USB_MEDIA_PREVIOUS,
} usb_media_key_t;
/* Sends one key stroke (press + release) to the PC within about 50 ms. Any task. False, and nothing is sent,
 * unless a PC has configured the device (USB_AUDIO_CONNECTED or USB_AUDIO_STREAMING). */
bool usb_audio_media_key(usb_media_key_t key);
