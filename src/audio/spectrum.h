#pragma once
/*
 * Spectrum analysis for the visualiser: a windowed FFT of mono PCM, folded into log-spaced bands, plus the
 * bar animation (fast attack, slow fall, peak hold). Plain C with no ESP-IDF dependency, so the host test
 * (tests/spectrum_test.c) runs the same code as the firmware.
 *
 * The state is large (~19 KB of tables and work buffers); the firmware keeps it in PSRAM (viz.c). It is not
 * thread-safe: one task owns a spectrum_t.
 */
#include <stdint.h>

#define SPECTRUM_N      1024   /* FFT points: 23 ms at 44.1 kHz, 43 Hz per bin */
#define SPECTRUM_BANDS  32     /* log-spaced bands from SPECTRUM_F_LO to SPECTRUM_F_HI */
#define SPECTRUM_F_LO   40.0f  /* Hz, lower edge of the first band */
#define SPECTRUM_F_HI   16000.0f   /* Hz, upper edge of the last band (lowered to just under Nyquist for low rates) */

typedef struct {
    /* Tables, set by spectrum_init() */
    float window[SPECTRUM_N];          /* Hann window, applied before the FFT */
    float cos_t[SPECTRUM_N / 2];       /* twiddle factors e^(-2 pi i k / N) */
    float sin_t[SPECTRUM_N / 2];
    uint16_t bitrev[SPECTRUM_N];       /* bit-reversed index for the in-place FFT */
    /* Band layout for the current sample rate, set by spectrum_set_rate(): band b covers the FFT bins
     * edge[b] .. edge[b + 1] - 1 */
    unsigned rate;
    uint16_t edge[SPECTRUM_BANDS + 1];
    /* FFT work buffers */
    float re[SPECTRUM_N];
    float im[SPECTRUM_N];
    /* Animated bars, 0..1 (spectrum_animate) */
    float level[SPECTRUM_BANDS];
    float peak[SPECTRUM_BANDS];
    float peak_hold_ms[SPECTRUM_BANDS];   /* time left before the peak marker starts to fall */
} spectrum_t;

/* Fills the window, twiddle and bit-reversal tables and clears the bars. Sets the band layout for 44.1 kHz. */
void spectrum_init(spectrum_t *s);

/* Lays the bands out for PCM at `rate` Hz. Every band gets at least one FFT bin and the edges strictly
 * increase, so at the low end (where log bands are narrower than a bin) neighbouring bands are one bin each. */
void spectrum_set_rate(spectrum_t *s, unsigned rate);

/* Analyses SPECTRUM_N mono samples and writes one value per band, 0..1: the strongest bin of the band in dB,
 * mapped from a -60 dB floor to 0 dB = a full-scale sine. Silence gives exactly 0. */
void spectrum_analyse(spectrum_t *s, const int16_t *mono, float bands[SPECTRUM_BANDS]);

/* Moves the bars towards `bands` after `dt_ms` milliseconds: they jump up at once and fall at a fixed speed,
 * and each peak marker holds for a moment before it falls too. Results in s->level and s->peak. */
void spectrum_animate(spectrum_t *s, const float bands[SPECTRUM_BANDS], float dt_ms);

/* Drops all bars and peaks to zero at once. */
void spectrum_reset(spectrum_t *s);
