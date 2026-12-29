/* Spectrum analysis for the visualiser. See spectrum.h.
 *
 * A plain iterative radix-2 complex FFT on the real input (imaginary part zero). A real-FFT packing trick would
 * halve the work, but at 1024 points and ~25 frames a second the plain version is a fraction of a millisecond
 * per frame and much easier to check. esp-dsp was not used: it would add a managed component for one FFT. */
#include <math.h>
#include <string.h>
#include "spectrum.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define LOG2_N        10        /* log2(SPECTRUM_N) */
#define DB_FLOOR      -60.0f    /* maps to 0 */
#define DB_TOP        0.0f      /* maps to 1: a full-scale sine */
#define FALL_PER_S    1.6f      /* bar fall speed, full height per second */
#define PEAK_HOLD_MS  400.0f    /* peak marker stays put this long ... */
#define PEAK_FALL_PER_S 0.5f    /* ... then falls this fast */

void spectrum_init(spectrum_t *s)
{
    memset(s, 0, sizeof(*s));
    for (int i = 0; i < SPECTRUM_N; i++) {
        s->window[i] = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * i / (SPECTRUM_N - 1));
        unsigned r = 0;
        for (int b = 0; b < LOG2_N; b++)
            if (i & (1 << b)) r |= 1u << (LOG2_N - 1 - b);
        s->bitrev[i] = r;
    }
    for (int k = 0; k < SPECTRUM_N / 2; k++) {
        s->cos_t[k] = cosf(2.0f * (float)M_PI * k / SPECTRUM_N);
        s->sin_t[k] = -sinf(2.0f * (float)M_PI * k / SPECTRUM_N);
    }
    spectrum_set_rate(s, 44100);
}

void spectrum_set_rate(spectrum_t *s, unsigned rate)
{
    if (!rate) rate = 44100;
    s->rate = rate;
    const float bin_hz = (float)rate / SPECTRUM_N;
    float hi = SPECTRUM_F_HI;
    if (hi > 0.95f * rate / 2) hi = 0.95f * rate / 2;   /* e.g. the 22.05 kHz alarm: stop below Nyquist */
    const float ratio = powf(hi / SPECTRUM_F_LO, 1.0f / SPECTRUM_BANDS);
    float f = SPECTRUM_F_LO;
    for (int b = 0; b <= SPECTRUM_BANDS; b++, f *= ratio) {
        int e = (int)lroundf(f / bin_hz);
        /* At least one bin per band (and never DC): low bands that are narrower than a bin get one bin each.
         * The top end has many bins per band, so it still fits under N/2 (checked by the host test). */
        int min = b ? s->edge[b - 1] + 1 : 1;
        if (e < min) e = min;
        if (e > SPECTRUM_N / 2) e = SPECTRUM_N / 2;
        s->edge[b] = (uint16_t)e;
    }
}

/* In-place radix-2 decimation-in-time FFT of s->re / s->im */
static void fft(spectrum_t *s)
{
    float *re = s->re, *im = s->im;
    for (int i = 0; i < SPECTRUM_N; i++) {
        int j = s->bitrev[i];
        if (j > i) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int size = 2; size <= SPECTRUM_N; size <<= 1) {
        int half = size >> 1, step = SPECTRUM_N / size;   /* twiddle stride for this stage */
        for (int start = 0; start < SPECTRUM_N; start += size) {
            for (int k = 0; k < half; k++) {
                float wr = s->cos_t[k * step], wi = s->sin_t[k * step];
                int a = start + k, b = a + half;
                float tr = re[b] * wr - im[b] * wi;
                float ti = re[b] * wi + im[b] * wr;
                re[b] = re[a] - tr;
                im[b] = im[a] - ti;
                re[a] += tr;
                im[a] += ti;
            }
        }
    }
}

void spectrum_analyse(spectrum_t *s, const int16_t *mono, float bands[SPECTRUM_BANDS])
{
    for (int i = 0; i < SPECTRUM_N; i++) {
        s->re[i] = mono[i] * (1.0f / 32768.0f) * s->window[i];
        s->im[i] = 0.0f;
    }
    fft(s);
    /* A full-scale sine centred on a bin reaches |X| = N/4 through the Hann window (amplitude 1 * N/2 * 0.5) */
    const float full_scale = (SPECTRUM_N / 4.0f) * (SPECTRUM_N / 4.0f);
    const float floor_power = full_scale * powf(10.0f, DB_FLOOR / 10.0f);
    for (int b = 0; b < SPECTRUM_BANDS; b++) {
        float best = 0.0f;
        for (int k = s->edge[b]; k < s->edge[b + 1]; k++) {
            float p = s->re[k] * s->re[k] + s->im[k] * s->im[k];
            if (p > best) best = p;
        }
        /* Below the floor (silence included) is exactly 0: also keeps log10 away from zero */
        if (best <= floor_power) {
            bands[b] = 0.0f;
            continue;
        }
        float db = 10.0f * log10f(best / full_scale);
        float v = (db - DB_FLOOR) / (DB_TOP - DB_FLOOR);
        bands[b] = v > 1.0f ? 1.0f : v;
    }
}

void spectrum_animate(spectrum_t *s, const float bands[SPECTRUM_BANDS], float dt_ms)
{
    const float fall = FALL_PER_S * dt_ms / 1000.0f;
    const float peak_fall = PEAK_FALL_PER_S * dt_ms / 1000.0f;
    for (int b = 0; b < SPECTRUM_BANDS; b++) {
        float l = s->level[b] - fall;
        s->level[b] = bands[b] > l ? bands[b] : (l > 0.0f ? l : 0.0f);
        if (s->level[b] >= s->peak[b]) {
            s->peak[b] = s->level[b];
            s->peak_hold_ms[b] = PEAK_HOLD_MS;
        } else if (s->peak_hold_ms[b] > 0.0f) {
            s->peak_hold_ms[b] -= dt_ms;
        } else {
            float p = s->peak[b] - peak_fall;
            s->peak[b] = p > s->level[b] ? p : s->level[b];
        }
    }
}

void spectrum_reset(spectrum_t *s)
{
    memset(s->level, 0, sizeof(s->level));
    memset(s->peak, 0, sizeof(s->peak));
    memset(s->peak_hold_ms, 0, sizeof(s->peak_hold_ms));
}
