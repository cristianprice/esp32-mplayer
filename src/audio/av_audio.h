#pragma once
/*
 * Sound track of a video, played by the audio engine (audio.c's task) through the normal output (DAC or
 * Bluetooth, output.h), and the audio clock the video follows.
 *
 * Producer / consumer:
 *   - The video player task (video.c) is the producer. It reads the compressed audio packets from the file
 *     ahead of time (about AV_AUDIO_AHEAD_MS) and queues them in a PSRAM ring buffer: av_audio_push_begin()
 *     gives room in the ring, the packet is read straight into it, av_audio_push_end() commits it.
 *   - The audio task is the consumer (av_audio_run(), started by a request posted from av_audio_open()). It
 *     waits until the producer has primed the ring, then decodes packet by packet (MP3 and AAC through
 *     esp_audio_codec's simple decoder, the same parsers the music player uses: raw AAC frames get an ADTS
 *     header in front when they are queued; PCM is converted directly), writes 16-bit stereo to the output
 *     in ~10 ms slices and advances the audio clock (avsync.h) after each.
 *
 * The clock is the master: the video shows each picture when av_audio_clock_us() reaches its time. It
 * reports false (no clock) before the sound starts, after it ended or failed, so the video then runs from its
 * own timer instead. Pause freezes it; the output is muted (DAC) or held (Bluetooth) meanwhile.
 *
 * Starting a sound track interrupts music and radio (the request replaces them; they are not resumed). The
 * timer alarm interrupts the sound track in turn; the video then carries on silently.
 *
 * Thread safety: the producer functions and av_audio_open/close/pause are for the video task or the UI;
 * av_audio_run() runs on the audio task only. Shared state is guarded by a spinlock.
 * Memory: the ring (up to AV_AUDIO_RING_MAX) and the decoder buffers are PSRAM; nothing new in internal RAM
 * besides a few words of state.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define AV_AUDIO_AHEAD_MS   2000          /* audio read ahead of the clock (refilled when below half of it) */
#define AV_AUDIO_RING_MIN   (64 * 1024)
#define AV_AUDIO_RING_MAX   (768 * 1024)  /* 2 s of 48 kHz stereo 16-bit PCM plus headroom */
#define AV_AUDIO_ITEM_MAX   (16 * 1024)   /* largest packet queued at once; PCM is split to this */

typedef enum { AV_CODEC_PCM, AV_CODEC_MP3, AV_CODEC_AAC } av_codec_t;

typedef struct {
    av_codec_t codec;
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits;            /* PCM sample size: 8, 16, 24 or 32 */
    bool big_endian;          /* PCM byte order */
    bool signed8;             /* PCM 8-bit samples are signed (QuickTime 'twos'); WAV/AVI 8-bit is unsigned */
    uint8_t asc[16];          /* AAC: AudioSpecificConfig (the packets are raw frames without ADTS headers) */
    uint8_t asc_len;
    int64_t start_us;         /* media time of the first sample (AVI stream start delay) */
    uint32_t byte_rate;       /* estimated bytes per second of the packets: sizes the ring */
} av_audio_format_t;

/* Creates the ring and asks the audio task to play the sound track. ESP_ERR_NOT_SUPPORTED if the format
 * cannot be played (e.g. 12-bit PCM), ESP_ERR_NO_MEM, or ESP_ERR_INVALID_STATE if the audio engine is not
 * running. */
esp_err_t av_audio_open(const av_audio_format_t *fmt);

/* Stops the sound track (if open), waits for the audio task to let go of the ring and frees it. */
void av_audio_close(void);

/* Reserves len bytes (<= AV_AUDIO_ITEM_MAX) at the tail of the ring without waiting. Returns the pointer to
 * fill, or NULL when the ring is full (try again later). Commit it with av_audio_push_end(). */
void *av_audio_push_begin(size_t len);
void av_audio_push_end(void *item);

/* The producer has queued enough to start (or everything there is): output may begin. */
void av_audio_primed(void);
/* No more packets will come; the sound ends once the ring is empty. */
void av_audio_eof(void);

/* Media time being heard (microseconds from the start of the file). False when there is no running audio
 * clock: not open, not started yet, finished, failed or interrupted. */
bool av_audio_clock_us(int64_t *us);

/* True once the sound track has stopped for good (end, decode error, or interrupted by the alarm). */
bool av_audio_done(void);

void av_audio_pause(bool pause);

/* Audio task only: plays the sound track opened by av_audio_open() until it ends, av_audio_close() is called
 * or interrupted() returns true. */
void av_audio_run(bool (*interrupted)(void));
