/* Host test for src/audio/spectrum.c (visualiser FFT and bands):
 * cc -Wall -Wextra -Werror -Isrc/audio tests/spectrum_test.c src/audio/spectrum.c -lm && ./a.out */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "spectrum.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int failures;

#define CHECK(cond, ...)                         \
    do {                                         \
        if (!(cond)) {                           \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                 \
            printf("\n");                        \
            failures++;                          \
        }                                        \
    } while (0)

static spectrum_t s;   /* big: keep it off the stack */

/* Band whose bins hold the bin nearest to `hz` */
static int expected_band(double hz)
{
    int bin = (int)lround(hz * SPECTRUM_N / s.rate);
    for (int b = 0; b < SPECTRUM_BANDS; b++)
        if (bin >= s.edge[b] && bin < s.edge[b + 1]) return b;
    return -1;
}

static void sine(int16_t *pcm, double hz, unsigned rate, double amplitude)
{
    for (int i = 0; i < SPECTRUM_N; i++) pcm[i] = (int16_t)lround(amplitude * 32767.0 * sin(2 * M_PI * hz * i / rate));
}

static int argmax(const float *bands)
{
    int best = 0;
    for (int b = 1; b < SPECTRUM_BANDS; b++)
        if (bands[b] > bands[best]) best = b;
    return best;
}

static void test_layout(unsigned rate)
{
    spectrum_set_rate(&s, rate);
    CHECK(s.edge[0] >= 1, "%u Hz: first band includes DC", rate);
    for (int b = 0; b < SPECTRUM_BANDS; b++) CHECK(s.edge[b + 1] > s.edge[b], "%u Hz: band %d empty", rate, b);
    CHECK(s.edge[SPECTRUM_BANDS] <= SPECTRUM_N / 2, "%u Hz: last edge %u beyond Nyquist", rate, s.edge[SPECTRUM_BANDS]);
}

static void test_tones(unsigned rate)
{
    static const double tones[] = {100, 440, 1000, 3000, 8000};
    static int16_t pcm[SPECTRUM_N];
    float bands[SPECTRUM_BANDS];
    spectrum_set_rate(&s, rate);
    int previous = -1;
    for (size_t t = 0; t < sizeof(tones) / sizeof(tones[0]); t++) {
        double hz = tones[t];
        if (hz > 0.45 * rate) continue;
        sine(pcm, hz, rate, 0.5);
        spectrum_analyse(&s, pcm, bands);
        int want = expected_band(hz), got = argmax(bands);
        CHECK(want >= 0 && got == want, "%u Hz rate, %.0f Hz tone: loudest band %d, expected %d", rate, hz, got, want);
        /* -6 dB sine: about 0.9 on the -60..0 dB scale (Hann scalloping can take up to 1.4 dB off) */
        CHECK(bands[got] > 0.85f && bands[got] < 0.92f, "%u Hz rate, %.0f Hz tone: level %.3f", rate, hz, bands[got]);
        CHECK(got > previous, "%u Hz rate: %.0f Hz not above the previous tone's band", rate, hz);
        previous = got;
        /* Far-away bands stay low: the tone does not smear across the spectrum */
        for (int b = 0; b < SPECTRUM_BANDS; b++)
            if (abs(b - got) > 4) CHECK(bands[b] < 0.35f, "%u Hz rate, %.0f Hz tone: band %d at %.3f", rate, hz, b, bands[b]);
    }
}

static void test_silence(void)
{
    static int16_t pcm[SPECTRUM_N];   /* zeros */
    float bands[SPECTRUM_BANDS];
    spectrum_set_rate(&s, 44100);
    spectrum_analyse(&s, pcm, bands);
    for (int b = 0; b < SPECTRUM_BANDS; b++) CHECK(bands[b] == 0.0f, "silence: band %d = %f", b, bands[b]);
    /* A tiny DC offset / 1-LSB noise floor also reads as zero */
    for (int i = 0; i < SPECTRUM_N; i++) pcm[i] = (int16_t)(i & 1);
    spectrum_analyse(&s, pcm, bands);
    for (int b = 0; b < SPECTRUM_BANDS; b++) CHECK(bands[b] == 0.0f, "1 LSB noise: band %d = %f", b, bands[b]);
}

static void test_animation(void)
{
    float bands[SPECTRUM_BANDS] = {0};
    spectrum_reset(&s);
    bands[3] = 0.8f;
    spectrum_animate(&s, bands, 40);
    CHECK(s.level[3] == 0.8f && s.peak[3] == 0.8f, "attack: level %.3f peak %.3f", s.level[3], s.peak[3]);
    bands[3] = 0.0f;
    spectrum_animate(&s, bands, 40);
    CHECK(s.level[3] < 0.8f && s.level[3] > 0.6f, "fall: level %.3f", s.level[3]);
    CHECK(s.peak[3] == 0.8f, "peak holds: %.3f", s.peak[3]);
    for (int i = 0; i < 60; i++) spectrum_animate(&s, bands, 40);   /* 2.4 s: 0.4 s hold + 1.6 s peak fall */
    CHECK(s.level[3] == 0.0f && s.peak[3] == 0.0f, "decays to zero: level %.3f peak %.3f", s.level[3], s.peak[3]);
}

int main(void)
{
    spectrum_init(&s);
    const unsigned rates[] = {22050, 44100, 48000};
    for (int i = 0; i < 3; i++) {
        test_layout(rates[i]);
        test_tones(rates[i]);
    }
    test_silence();
    test_animation();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("spectrum: all tests passed\n");
    return 0;
}
