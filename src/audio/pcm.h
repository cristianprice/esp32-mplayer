#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PCM_UNITY_GAIN 10000

/* True for the sample widths pcm_to_stereo16() accepts: 8 (unsigned), 16, 24 (packed) or 32 bits. */
bool pcm_supported_bits(unsigned bits);

/* Converts interleaved little-endian PCM to 16-bit stereo, scaled by gain / PCM_UNITY_GAIN.
 * Mono is duplicated to both sides; only the first two of more channels are kept.
 * out must hold frames * 2 samples and must not overlap in. Returns the bytes written. */
size_t pcm_to_stereo16(const uint8_t *in, size_t frames, unsigned channels, unsigned bits, int gain, int16_t *out);

/* Scales count 16-bit samples in place by gain / PCM_UNITY_GAIN (gain 0..PCM_UNITY_GAIN). */
void pcm_apply_gain(int16_t *samples, size_t count, int gain);

/* Sample-rate converter for 16-bit stereo, used to turn any decoder rate into the 44.1 kHz that Bluetooth
 * (SBC) needs. Cubic (Catmull-Rom) interpolation between input frames; the position is kept as an exact
 * fraction, so long streams do not drift. The state carries over between calls, so a stream can be fed in
 * chunks of any size and comes out the same as in one piece. Equal rates are passed through unchanged. */
typedef struct {
    unsigned in_rate, out_rate;
    uint32_t phase;        /* position between window[1] and window[2], in 1/out_rate steps (< out_rate) */
    int16_t window[4][2];  /* the last four input frames, oldest first */
} pcm_resampler_t;

void pcm_resampler_init(pcm_resampler_t *r, unsigned in_rate, unsigned out_rate);
/* Upper bound for the frames pcm_resample() produces from `frames` input frames. */
size_t pcm_resample_max_out(const pcm_resampler_t *r, size_t frames);
/* Converts `frames` stereo frames from in into out (room for pcm_resample_max_out() frames, not overlapping
 * in). Returns the number of frames written. */
size_t pcm_resample(pcm_resampler_t *r, const int16_t *in, size_t frames, int16_t *out);
