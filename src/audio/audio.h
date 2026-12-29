#pragma once
/*
 * Audio engine: decodes files from the SD card (and radio streams) and plays them on a background task,
 * through the I2S DAC or, while connected, Bluetooth headphones/speakers (see output.h).
 * All functions are safe to call from the UI task and return immediately.
 */

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

/* Playback state, as last reported by the audio task */
typedef enum {
    AUDIO_IDLE, AUDIO_LOADING, AUDIO_PLAYING, AUDIO_PAUSED, AUDIO_FINISHED, AUDIO_ERROR
} audio_state_t;

/* Sets up the DAC mute pin, registers the decoders and starts the audio task. Call once at boot. */
esp_err_t audio_init(void);
/* True for the formats the player can decode: MP3, AAC, M4A, FLAC, WAV, OGG (Vorbis/Opus). */
bool audio_is_supported(const char *name);
/* Plays path and queues the other playable files of its folder (name order) after it. */
esp_err_t audio_play(const char *path);
/* Plays an internet radio stream (http:// or https:// URL to MP3, AAC/HE-AAC, Ogg or FLAC audio). The URL
 * becomes the current "track"; the queue is cleared. See radio/stream.h for the download side. */
esp_err_t audio_play_stream(const char *url);
/* True if the current (or last) track is a radio stream rather than a file. */
bool audio_is_stream(void);
/* Track name reported by audio_track() while USB audio plays. */
#define AUDIO_USB_TRACK "USB audio"
/* Plays the PC's USB audio stream (usbaudio/usb_audio.h) until the PC stops streaming; replaces whatever
 * plays, like audio_play(). Called by usb_audio when the PC starts a stream. */
esp_err_t audio_play_usb(void);
/* True if the current (or last) track is the USB audio stream. */
bool audio_is_usb(void);
/* Stops playback; the current track is remembered so it can be played again. */
void audio_stop(void);
/* Skips to the next queued track; does nothing on the last one. */
void audio_next(void);
/* Restarts the track after its first 3 seconds, otherwise goes to the previous one. */
void audio_previous(void);
/* Stops the music and beeps (timer alarm) until audio_stop() or another request, at most 60 s. */
void audio_alarm(void);
/* Stops music/radio and plays the sound track of the open video instead (for av_audio.c, see av_audio.h). */
esp_err_t audio_play_video_sound(void);
/* Pauses (true) or resumes (false) the current track; the amplifier is muted while paused. */
void audio_pause(bool pause);
audio_state_t audio_state(void);
/* Copies the current (or last) track path into path if given; returns its id, 0 if there is none.
 * The id changes whenever a track starts, so the UI can spot track changes. */
unsigned audio_track(char *path, size_t size);
/* Position of the current track in the queue (0-based) and the queue length. */
void audio_queue_position(int *index, int *count);
/* Seconds played of the current track. */
unsigned audio_elapsed_seconds(void);
/* Volume in percent (0..100). */
int audio_volume(void);
/* Changes the volume by 5 % per knob detent (positive = louder); returns the new level. */
int audio_adjust_volume(int detents);
/* Sets the volume in percent (clamped to 0..100); used when the volume is changed on the Bluetooth headphones. */
void audio_set_volume(int percent);
