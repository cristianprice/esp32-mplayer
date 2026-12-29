#pragma once
/*
 * Platform-independent helpers for playing a video's sound track (av_audio.c), host-tested by
 * tests/avsync_test.c:
 *   - the audio clock: how far playback has got, from the frames handed to the output, the output's delay
 *     (DMA ring, Bluetooth buffer and headphones) and the time since the last write;
 *   - the AAC AudioSpecificConfig parser (ISO/IEC 14496-3 1.6.2.1), which gives the raw-AAC decoder its rate
 *     and channel count;
 *   - PCM byte-order and sign fixes, so every PCM flavour reaches pcm_to_stereo16() as little-endian
 *     (unsigned 8-bit).
 * The clock is not thread-safe by itself: av_audio.c guards it with a spinlock.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- audio clock ----
 *
 * Model: at each write, `written` frames have gone to the output and `delay_us` of them are still queued in
 * front of the speaker, so what is heard right now is written - delay. Between writes the position moves on
 * with the wall clock, but never past `written` (if the decoder falls behind, the output plays silence and
 * the picture must wait). Reported positions never go backwards, so small errors in the delay estimate only
 * slow the clock down for a moment instead of making the picture jump back. Paused: the position is frozen.
 * All times in microseconds; `now` is any monotonic clock (esp_timer_get_time() on the device). */
typedef struct {
    uint32_t rate;           /* frames per second of the written audio */
    int64_t start_us;        /* media time of the first frame (stream start delay) */
    uint64_t written;        /* frames written to the output so far */
    int64_t anchor_pos;      /* estimated position (us from the first frame) at anchor_t */
    int64_t anchor_t;
    int64_t last;            /* last position returned: positions never go backwards */
    bool started;            /* at least one write happened */
    bool paused;
} avclock_t;

void avclock_init(avclock_t *c, uint32_t rate, int64_t start_us);
/* Records that `frames` more frames were written at `now`; delay_us is the output's queue in front of them. */
void avclock_written(avclock_t *c, uint32_t frames, uint32_t delay_us, int64_t now);
/* Media time being heard at `now` (start_us + position). Before the first write: start_us. */
int64_t avclock_now(avclock_t *c, int64_t now);
/* Pause freezes the position at `now`; resume lets it move on from there. */
void avclock_pause(avclock_t *c, bool pause, int64_t now);

/* ---- AAC AudioSpecificConfig and ADTS ----
 * MP4 and AVI store raw AAC frames plus one AudioSpecificConfig. The decoder path the music player already
 * uses (esp_audio_codec's AAC parser) wants ADTS streams, so each raw frame gets a 7-byte ADTS header
 * (ISO/IEC 13818-7 / 14496-3 1.A.2) built from the config. */
#define AAC_ADTS_HEADER 7

typedef struct {
    uint8_t object_type;     /* core object type: 1 Main, 2 LC, 3 SSR, 4 LTP */
    uint8_t sf_index;        /* core samplingFrequencyIndex (0-12) */
    uint32_t sample_rate;    /* core sample rate */
    uint32_t out_rate;       /* rate after explicit SBR (HE-AAC), else = sample_rate */
    uint8_t chan_config;     /* channelConfiguration (0 = in a program config element) */
    uint8_t channels;        /* channels it means (1-6, 8 for config 7); 0 for config 0 */
    bool sbr;                /* explicit SBR/PS signalling (object type 5 or 29) */
} aac_asc_t;

/* Parses an AudioSpecificConfig. False when it is too short, not AAC (core object types 1-4, optionally
 * under 5/29), or uses a sample rate without an index (ADTS cannot carry those). */
bool aac_asc_parse(const uint8_t *p, size_t len, aac_asc_t *out);

/* Writes the ADTS header for one raw frame of payload_len bytes. False if the frame is too long for ADTS
 * (13-bit length) or the config has no channel configuration. */
bool aac_adts_header(const aac_asc_t *asc, size_t payload_len, uint8_t out[AAC_ADTS_HEADER]);

/* ---- PCM normalisation ---- */
/* Turns `bytes` of PCM with samples of `bits` into the form pcm_to_stereo16() takes, in place: big-endian
 * samples are byte-swapped, signed 8-bit samples become unsigned. */
void pcm_normalize(uint8_t *p, size_t bytes, unsigned bits, bool big_endian, bool signed8);
