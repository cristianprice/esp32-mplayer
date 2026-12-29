/* Sample-format conversion for the DAC. See pcm.h. Kept free of ESP-IDF calls so it can be host-tested. */
#include <string.h>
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

void pcm_apply_gain(int16_t *samples, size_t count, int gain)
{
    if (gain >= PCM_UNITY_GAIN) return;
    for (size_t i = 0; i < count; i++) samples[i] = (int32_t)samples[i] * gain / PCM_UNITY_GAIN;
}

void pcm_resampler_init(pcm_resampler_t *r, unsigned in_rate, unsigned out_rate)
{
    memset(r, 0, sizeof(*r));
    r->in_rate = in_rate;
    r->out_rate = out_rate;
}

size_t pcm_resample_max_out(const pcm_resampler_t *r, size_t frames)
{
    if (r->in_rate == r->out_rate) return frames;
    return (size_t)((uint64_t)frames * r->out_rate / r->in_rate) + 2;
}

/* Catmull-Rom spline through x0..x3, evaluated between x1 and x2 at t / 32768 (t in 0..32767) */
static int16_t cubic(int32_t x0, int32_t x1, int32_t x2, int32_t x3, int64_t t)
{
    int64_t c1 = x2 - x0;
    int64_t c2 = 2 * x0 - 5 * x1 + 4 * x2 - x3;
    int64_t c3 = 3 * (x1 - x2) + x3 - x0;
    int64_t v = ((((c3 * t) >> 15) + c2) * t) >> 15;
    v = ((v + c1) * t) >> 15;
    int64_t y = x1 + v / 2;
    return y > INT16_MAX ? INT16_MAX : y < INT16_MIN ? INT16_MIN : (int16_t)y;
}

size_t pcm_resample(pcm_resampler_t *r, const int16_t *in, size_t frames, int16_t *out)
{
    if (r->in_rate == r->out_rate) {
        memcpy(out, in, frames * 2 * sizeof(*out));
        return frames;
    }
    size_t produced = 0;
    for (size_t i = 0; i < frames; i++, in += 2) {
        /* Slide the window: outputs are now due between window[1] and window[2] */
        memmove(r->window[0], r->window[1], 3 * sizeof(r->window[0]));
        r->window[3][0] = in[0];
        r->window[3][1] = in[1];
        /* Every output frame advances the position by in_rate; every input frame moves the window by out_rate */
        while (r->phase < r->out_rate) {
            int64_t t = ((int64_t)r->phase << 15) / r->out_rate;
            for (int c = 0; c < 2; c++)
                *out++ = cubic(r->window[0][c], r->window[1][c], r->window[2][c], r->window[3][c], t);
            produced++;
            r->phase += r->in_rate;
        }
        r->phase -= r->out_rate;
    }
    return produced;
}
