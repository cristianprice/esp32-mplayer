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
