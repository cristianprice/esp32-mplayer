/* Host test for src/audio/avsync.c: the A/V audio clock, the AAC AudioSpecificConfig parser and ADTS header,
 * PCM normalisation.
 *   cc -Wall -Wextra -Werror -Isrc/audio tests/avsync_test.c src/audio/avsync.c && ./a.out
 *
 * The clock is driven by a simulated output: a DAC-like sink with a fixed queue (delay) that plays in real
 * time, fed in writes of a given size the moment there is room (as a blocking I2S write does). At every
 * simulated millisecond the clock must be within a tolerance of what the speaker really plays. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "avsync.h"

#define RATE 44100

/* Runs `ms` of playback with writes of `chunk` frames into a sink that holds `queue_us` of audio, and returns
 * the worst |clock - truly heard| in microseconds. Also checks the clock never goes backwards. */
static int64_t simulate(uint32_t chunk, uint32_t queue_us, int ms, int64_t start_us)
{
    avclock_t c;
    avclock_init(&c, RATE, start_us);
    uint64_t written = 0;            /* frames handed to the sink */
    int64_t t0 = 1000000;            /* arbitrary timer origin */
    int64_t play_start = -1;         /* sink starts playing at the first write */
    int64_t busy_until = -1;         /* a blocking write in progress returns at this time */
    int64_t worst = 0, prev = INT64_MIN;
    for (int64_t t = t0; t < t0 + ms * 1000LL; t += 100) {
        /* Audio heard so far: real time since the sink started, but never more than was written */
        int64_t heard = 0;
        if (play_start >= 0) {
            heard = t - play_start;
            int64_t w = (int64_t)(written * 1000000 / RATE);
            if (heard > w) heard = w;
        }
        /* Blocking write semantics: the decoder writes again as soon as the last write returned; a write
         * returns once all its data is in the queue, i.e. when the queue has drained to queue_us */
        if (busy_until < 0) {
            int64_t queued_us = (int64_t)(written * 1000000 / RATE) - heard;
            int64_t chunk_us = (int64_t)chunk * 1000000 / RATE;
            int64_t wait = queued_us + chunk_us - (int64_t)queue_us;
            written += chunk;
            if (play_start < 0) play_start = t;
            busy_until = t + (wait > 0 ? wait : 0);
        }
        if (busy_until >= 0 && t >= busy_until) {
            /* Returned: the queue is about full, which is the delay the output reports */
            avclock_written(&c, chunk, queue_us, t);
            busy_until = -1;
        }
        int64_t now = avclock_now(&c, t);
        assert(now >= prev);
        prev = now;
        if (t - t0 > 200000) {       /* after start-up */
            int64_t err = llabs(now - start_us - heard);
            if (err > worst) worst = err;
        }
    }
    return worst;
}

static void clock_tests(void)
{
    /* 10 ms slices into the DAC's 33 ms DMA ring: within a few ms of the truth */
    int64_t e = simulate(441, 32653, 3000, 0);
    printf("10 ms writes, 33 ms queue: worst error %lld us\n", (long long)e);
    assert(e < 12000);
    /* Same with a negative start (MP4 AAC priming) */
    e = simulate(441, 32653, 3000, -23220);
    assert(e < 12000);
    /* Bluetooth-like: 10 ms slices, a 300 ms queue */
    e = simulate(441, 300000, 4000, 0);
    printf("10 ms writes, 300 ms queue: worst error %lld us\n", (long long)e);
    assert(e < 12000);
    /* Why av_audio slices its writes: one 93 ms write per anchor into a 33 ms queue lets the clock run only
     * 33 ms past each anchor, so it stalls for ~60 ms per write */
    e = simulate(4096, 32653, 3000, 0);
    printf("93 ms writes, 33 ms queue: worst error %lld us (stalls)\n", (long long)e);
    assert(e > 40000);

    /* Before the first write: the start time */
    avclock_t c;
    avclock_init(&c, RATE, 5000);
    assert(avclock_now(&c, 123) == 5000);

    /* Pause freezes, resume continues from there */
    avclock_init(&c, 1000, 0);                    /* 1000 frames/s: 1 frame = 1 ms */
    avclock_written(&c, 500, 100000, 0);          /* 500 ms written, 100 ms queued: 400 ms heard at t=0 */
    assert(avclock_now(&c, 0) == 400000);
    assert(avclock_now(&c, 50000) == 450000);
    avclock_pause(&c, true, 50000);
    assert(avclock_now(&c, 900000) == 450000);    /* frozen */
    avclock_pause(&c, false, 1000000);
    assert(avclock_now(&c, 1020000) == 470000);   /* moves on from the frozen point */
    /* Starved: never past what was written */
    assert(avclock_now(&c, 9000000) == 500000);
    /* A later write whose estimate is behind does not move the clock back */
    avclock_written(&c, 10, 200000, 9000000);     /* 510 written - 200 queued = 310 ms */
    assert(avclock_now(&c, 9000000) == 500000);
}

static void asc_tests(void)
{
    aac_asc_t a;
    uint8_t h[AAC_ADTS_HEADER];

    /* AAC-LC 44.1 kHz mono (ffmpeg's default for the test clips) */
    const uint8_t lc[] = {0x12, 0x08};
    assert(aac_asc_parse(lc, sizeof(lc), &a));
    assert(a.object_type == 2 && a.sf_index == 4 && a.sample_rate == 44100 && a.channels == 1 && !a.sbr);
    assert(aac_adts_header(&a, 100, h));
    /* FF F1 | profile 1 (LC), index 4, private 0, channel config 1 -> 0101 0000 0 -> 0x50, 0x40 | length 107 */
    const uint8_t want[] = {0xFF, 0xF1, 0x50, 0x40 | (107 >> 11), (107 >> 3) & 0xFF, ((107 & 7) << 5) | 0x1F, 0xFC};
    assert(!memcmp(h, want, sizeof(want)));

    /* AAC-LC 48 kHz stereo: 00010 0011 0010 000 = 0x11 0x90 */
    const uint8_t st[] = {0x11, 0x90};
    assert(aac_asc_parse(st, sizeof(st), &a) && a.sample_rate == 48000 && a.channels == 2 && a.sf_index == 3);

    /* Explicit HE-AAC: object type 5, core 24 kHz (index 6), stereo, extension 48 kHz (index 3), core LC:
     * 00101 0110 0010 0011 00010 (0..) -> 0x2B 0x11 0x88 0x00 */
    const uint8_t he[] = {0x2B, 0x11, 0x88, 0x00};
    assert(aac_asc_parse(he, sizeof(he), &a));
    assert(a.sbr && a.object_type == 2 && a.sample_rate == 24000 && a.out_rate == 48000 && a.channels == 2);
    assert(aac_adts_header(&a, 10, h) && (h[2] >> 6) == 1 && ((h[2] >> 2) & 15) == 6);   /* core in ADTS */

    /* Refused: too short, not AAC (object type 0), channel config 0 cannot be put in ADTS, frame too long */
    assert(!aac_asc_parse(lc, 1, &a));
    const uint8_t zero[] = {0x00, 0x00};
    assert(!aac_asc_parse(zero, 2, &a));
    const uint8_t pce[] = {0x12, 0x00};            /* LC, 44.1 kHz, channel config 0 */
    assert(aac_asc_parse(pce, 2, &a) && a.channels == 0 && !aac_adts_header(&a, 10, h));
    assert(aac_asc_parse(lc, 2, &a) && !aac_adts_header(&a, 9000, h));
}

static void pcm_tests(void)
{
    uint8_t be16[] = {0x12, 0x34, 0xAB, 0xCD};
    pcm_normalize(be16, 4, 16, true, false);
    assert(be16[0] == 0x34 && be16[1] == 0x12 && be16[2] == 0xCD && be16[3] == 0xAB);
    uint8_t be24[] = {1, 2, 3, 4, 5, 6};
    pcm_normalize(be24, 6, 24, true, false);
    assert(be24[0] == 3 && be24[1] == 2 && be24[2] == 1 && be24[3] == 6 && be24[5] == 4);
    uint8_t le[] = {1, 2};
    pcm_normalize(le, 2, 16, false, false);
    assert(le[0] == 1 && le[1] == 2);
    uint8_t s8[] = {0x00, 0x7F, 0x80, 0xFF};       /* 0, 127, -128, -1 */
    pcm_normalize(s8, 4, 8, true, true);
    assert(s8[0] == 0x80 && s8[1] == 0xFF && s8[2] == 0x00 && s8[3] == 0x7F);
    uint8_t u8[] = {0x80};
    pcm_normalize(u8, 1, 8, false, false);
    assert(u8[0] == 0x80);
}

int main(void)
{
    clock_tests();
    asc_tests();
    pcm_tests();
    printf("avsync_test: ok\n");
    return 0;
}
