/* Sample-format conversion for the DAC. See pcm.h. Kept free of ESP-IDF calls so it can be host-tested. */
#include "pcm.h"

bool pcm_supported_bits(unsigned bits)
{
    return bits == 8 || bits == 16 || bits == 24 || bits == 32;
}

/* Reads one little-endian sample of the given width and returns it as a signed 16-bit value.
 * Wider samples keep their top 16 bits (the low bits are below what the 16-bit output can carry).
 * 8-bit PCM is unsigned (WAV convention), centred on 128. */
static int32_t sample16(const uint8_t *p, unsigned bits)
{
    switch (bits) {
    case 8: return ((int32_t)p[0] - 128) * 256;
    case 16: return (int16_t)(p[0] | p[1] << 8);
    case 24: return (int16_t)(p[1] | p[2] << 8);
    default: return (int16_t)(p[2] | p[3] << 8);
    }
}

size_t pcm_to_stereo16(const uint8_t *in, size_t frames, unsigned channels, unsigned bits, int gain, int16_t *out)
{
    size_t width = bits / 8, stride = width * channels;   /* bytes per sample, bytes per frame */
    for (size_t i = 0; i < frames; i++, in += stride) {
        int32_t left = sample16(in, bits);
        int32_t right = channels == 1 ? left : sample16(in + width, bits);
        /* gain <= PCM_UNITY_GAIN, so the result always fits back into 16 bits */
        *out++ = left * gain / PCM_UNITY_GAIN;
        *out++ = right * gain / PCM_UNITY_GAIN;
    }
    return frames * 2 * sizeof(*out);
}
