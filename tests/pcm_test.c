/* Host test for src/audio/pcm.c: cc -Isrc/audio tests/pcm_test.c src/audio/pcm.c && ./a.out */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "pcm.h"

/* 8-bit WAV samples are unsigned; mono is copied to both channels */
static void widens_unsigned_8bit_mono(void)
{
    const uint8_t in[] = {0, 128, 255};
    int16_t out[6];
    assert(pcm_to_stereo16(in, 3, 1, 8, PCM_UNITY_GAIN, out) == sizeof(out));
    assert(out[0] == -32768 && out[1] == -32768);
    assert(out[2] == 0 && out[3] == 0);
    assert(out[4] == 32512 && out[5] == 32512);
}

/* 24-bit samples keep their top 16 bits */
static void narrows_24bit_stereo(void)
{
    const uint8_t in[] = {0xff, 0x34, 0x12, 0x00, 0x00, 0x80};
    int16_t out[2];
    pcm_to_stereo16(in, 1, 2, 24, PCM_UNITY_GAIN, out);
    assert(out[0] == 0x1234 && out[1] == -32768);
}

/* Extra channels are dropped and the gain scales every sample */
static void keeps_first_two_channels_with_gain(void)
{
    const uint8_t in[] = {0x00, 0x00, 0xe8, 0x03, 0x00, 0x00, 0x30, 0xf8, 0x11, 0x11, 0x11, 0x11};
    int16_t out[2];
    pcm_to_stereo16(in, 1, 3, 32, PCM_UNITY_GAIN / 4, out);
    assert(out[0] == 250 && out[1] == -500);
}

static void gain_scales_in_place(void)
{
    int16_t s[] = {1000, -1000, 32767, -32768};
    pcm_apply_gain(s, 4, PCM_UNITY_GAIN / 2);
    assert(s[0] == 500 && s[1] == -500 && s[2] == 16383 && s[3] == -16384);
}

/* Equal rates are copied unchanged, without delay */
static void resampler_passes_equal_rates(void)
{
    pcm_resampler_t r;
    pcm_resampler_init(&r, 44100, 44100);
    const int16_t in[] = {1, 2, 3, 4, 5, 6};
    int16_t out[6];
    assert(pcm_resample(&r, in, 3, out) == 3);
    assert(memcmp(in, out, sizeof(in)) == 0);
}

/* Frame counts follow the rate ratio exactly over a long run, for down- and up-sampling */
static void resampler_keeps_the_ratio(unsigned in_rate)
{
    static int16_t in[4800 * 2], out[9000 * 2];
    pcm_resampler_t r;
    pcm_resampler_init(&r, in_rate, 44100);
    size_t total = 0;
    for (unsigned left = 10 * in_rate; left;) {
        unsigned len = left < 480 ? left : 480;
        assert(pcm_resample_max_out(&r, len) <= 9000);
        total += pcm_resample(&r, in, len, out);
        left -= len;
    }
    assert(total >= 441000 - 1 && total <= 441000 + 1);
}

/* A constant level stays constant (after the start-up ramp from the zero history) and the left and right
 * channels stay apart */
static void resampler_keeps_dc_and_channels(void)
{
    int16_t in[200 * 2], out[1000 * 2];
    for (int i = 0; i < 200; i++) {
        in[2 * i] = 10000;
        in[2 * i + 1] = -20000;
    }
    pcm_resampler_t r;
    pcm_resampler_init(&r, 22050, 44100);
    size_t n = pcm_resample(&r, in, 200, out);
    assert(n >= 399 && n <= 401);
    for (size_t i = 8; i < n; i++) assert(out[2 * i] == 10000 && out[2 * i + 1] == -20000);
}

/* Feeding a stream in odd-sized chunks gives exactly the same output as feeding it in one piece */
static void resampler_is_chunk_independent(void)
{
    static int16_t in[1000 * 2], whole[1200 * 2], parts[1200 * 2];
    for (int i = 0; i < 2000; i++) in[i] = (int16_t)((i * 7919) % 30000 - 15000);
    pcm_resampler_t a, b;
    pcm_resampler_init(&a, 48000, 44100);
    pcm_resampler_init(&b, 48000, 44100);
    size_t n = pcm_resample(&a, in, 1000, whole);
    size_t m = 0;
    for (size_t pos = 0, step = 1; pos < 1000; pos += step, step = step * 3 % 97 + 1) {
        size_t len = pos + step > 1000 ? 1000 - pos : step;
        m += pcm_resample(&b, in + 2 * pos, len, parts + 2 * m);
    }
    assert(n == m && memcmp(whole, parts, n * 2 * sizeof(int16_t)) == 0);
}

int main(void)
{
    assert(pcm_supported_bits(16) && !pcm_supported_bits(12));
    widens_unsigned_8bit_mono();
    narrows_24bit_stereo();
    keeps_first_two_channels_with_gain();
    gain_scales_in_place();
    resampler_passes_equal_rates();
    resampler_keeps_the_ratio(48000);
    resampler_keeps_the_ratio(22050);
    resampler_keeps_the_ratio(32000);
    resampler_keeps_dc_and_channels();
    resampler_is_chunk_independent();
    puts("pcm_test: all passed");
}
