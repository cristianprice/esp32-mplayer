#pragma once
/*
 * Video playback engine: Motion-JPEG from the SD card, decoded by the ESP32-S31's hardware JPEG codec.
 *
 * Supported containers:
 *   - raw .mjpeg / .mjpg: JPEG pictures back to back (as produced by e.g.
 *     `ffmpeg -i in.mp4 -vf scale=360:360 -q:v 5 -f mjpeg out.mjpeg`); played at VIDEO_DEFAULT_FPS.
 *   - .avi with an MJPEG video stream (avi.c); the frame rate comes from the AVI header. OpenDML files over
 *     1 GB (RIFF 'AVIX' parts) play to the end, up to the 2 GB limit of this C library's 32-bit off_t.
 *   - .mp4 / .mov / .m4v with a Motion-JPEG video track (mp4.c); every frame is shown for its own duration
 *     from the sample table. The index may be at the start or the end of the file. Files over 2 GB are refused
 *     (32-bit off_t in this C library).
 *     H.264/H.265 and other codecs are refused with a message (video_error_text()) telling how to convert:
 *     `ffmpeg -i in.mp4 -vf scale=360:-2 -c:v mjpeg -q:v 5 out.mp4`
 *
 * Sound: the first audio stream plays in sync with the picture through the audio engine (DAC or Bluetooth,
 * see av_audio.h): AVI with PCM, MP3 or AAC; MP4/MOV with AAC, MP3 or PCM ('sowt', 'twos', 'lpcm', 'raw ').
 * The audio clock paces the pictures. A file without sound, or with a sound format that cannot be played,
 * plays silently and video_note_text() says so. Starting a video with sound stops the music.
 *
 * A background task reads and decodes frames into one of two RGB565 buffers and paces them to the clock.
 * The UI polls video_take_frame() from an LVGL timer and shows whatever frame is ready, so the engine
 * has no LVGL dependency. Pictures are not scaled: 360x360 (or smaller) frames give the best result.
 */
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define VIDEO_DEFAULT_FPS 25    /* raw MJPEG files carry no timing information */

/* The ffmpeg command shown when a file cannot be played, to make one that can */
#define VIDEO_CONVERT_CMD "ffmpeg -i in.mp4 -vf scale=360:-2 -c:v mjpeg -q:v 5 out.mp4"

typedef enum {
    VIDEO_IDLE,      /* nothing opened */
    VIDEO_PLAYING,
    VIDEO_PAUSED,
    VIDEO_ENDED,     /* reached the end of the file; the last frame stays valid until video_close() */
    VIDEO_ERROR      /* file could not be opened/parsed, or a frame could not be decoded */
} video_state_t;

/* A decoded frame. Pixels are little-endian RGB565 (LVGL's native format); rows are stride bytes apart
 * because the hardware decoder pads the picture to whole 8/16 pixel blocks. */
typedef struct {
    const uint8_t *data;
    uint16_t width, height;   /* visible size */
    uint32_t stride;          /* bytes per row */
    uint32_t size;            /* bytes of the whole buffer (stride * padded height) */
    int index;                /* which of the two buffers (0/1); stays constant for a given buffer */
} video_frame_t;

/* True if the file name has an extension the engine can try to play (.avi, .mp4, .mov, .m4v, .mjpeg, .mjpg). */
bool video_is_supported(const char *name);

/* Starts playing path (closing any video already open). Returns ESP_OK if the file was opened and the
 * player task started; decode errors are reported later through video_state(). On failure,
 * video_error_text() says why when there is something useful to tell (e.g. an unsupported codec). */
esp_err_t video_open(const char *path);

/* Explanation of the last video_open() failure for the screen (several short lines, plain ASCII), or NULL
 * when there is nothing more specific than "cannot open". Valid until the next video_open(). */
const char *video_error_text(void);

/* A short note about the open video for the screen (plain ASCII, up to two lines), e.g. why it plays without
 * sound, or NULL. Valid until the next video_open(). */
const char *video_note_text(void);

/* Stops playback, waits for the player task to exit and frees all buffers. Frames returned earlier by
 * video_take_frame() must no longer be displayed after this call. Safe to call when nothing is open. */
void video_close(void);

/* Pauses or resumes playback, picture and sound together (no effect when ended or idle). */
void video_pause(bool pause);

video_state_t video_state(void);

/* Frames per second of the open video (0 when idle). */
float video_fps(void);

/* If a new frame was decoded since the last call, fills *out, marks the frame as being on screen and returns
 * true. The previously returned frame may be overwritten from then on, so the caller must switch the display
 * to the new frame immediately (same LVGL timer callback). */
bool video_take_frame(video_frame_t *out);
