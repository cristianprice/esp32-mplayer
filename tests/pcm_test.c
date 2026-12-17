/* Host test for src/audio/pcm.c: cc -Isrc/audio tests/pcm_test.c src/audio/pcm.c && ./a.out */
#include <assert.h>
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

int main(void)
{
    assert(pcm_supported_bits(16) && !pcm_supported_bits(12));
    widens_unsigned_8bit_mono();
    narrows_24bit_stereo();
    keeps_first_two_channels_with_gain();
}
