/* Host test for src/usbaudio/uac_core.c (USB audio drift FIFO and volume mapping):
 *   cc -Wall -Wextra -Werror -Isrc/usbaudio tests/uac_core_test.c src/usbaudio/uac_core.c -lm && ./a.out
 *
 * The drift tests simulate the real data path in 125 us steps (one USB high-speed microframe): the PC sends
 * samples at its own clock, a DAC with a 1440-frame DMA ring plays them at the device clock, and the audio
 * task tops the DMA ring up in 240-frame blocks read from the FIFO, exactly like play_usb() in audio.c. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "uac_core.h"

/* Same values as src/usbaudio/usb_audio.c and src/audio/output.c */
#define CAPACITY   8192
#define TARGET     1920
#define PREFILL    (TARGET + 1440)
#define MAX_PPM    2000
#define DMA_FRAMES 1440
#define BLOCK      240

static int16_t ring[CAPACITY * 2];

/* Frame i of a test signal: distinct values on both channels */
static int16_t sig(uint32_t i, int ch)
{
    return (int16_t)((i * 7 + ch * 3) & 0x7fff);
}

static void fill(int16_t *dst, uint32_t first, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        dst[2 * i] = sig(first + i, 0);
        dst[2 * i + 1] = sig(first + i, 1);
    }
}

/* Nothing comes out before the prefill level is reached */
static void waits_for_prefill(void)
{
    uac_fifo_t f;
    uac_fifo_init(&f, ring, CAPACITY, 100, 200, MAX_PPM);
    int16_t in[2 * 150], out[2 * 50];
    fill(in, 0, 150);
    assert(uac_fifo_write(&f, in, 150) == 150);
    out[0] = 1;
    assert(uac_fifo_read(&f, out, 50) == 0);
    for (int i = 0; i < 100; i++) assert(out[i] == 0);
    assert(uac_fifo_level(&f) == 150);   /* nothing consumed while waiting */
}

/* At the target level the ratio is exactly 1: samples come out unchanged, also across the ring's end */
static void passes_samples_through_at_target(void)
{
    uac_fifo_t f;
    uac_fifo_init(&f, ring, CAPACITY, 1001, 1001, MAX_PPM);
    static int16_t in[2 * 1001], out[2 * 1000];
    uint32_t written = 0, read = 0;
    /* Keep the level at 1000 + 1 (one frame of interpolation look-ahead) for many laps of the ring */
    fill(in, written, 1001);
    written += uac_fifo_write(&f, in, 1001);
    for (int lap = 0; lap < 40; lap++) {
        assert(uac_fifo_read(&f, out, 500) == 500);
        for (int i = 0; i < 500; i++) {
            assert(out[2 * i] == sig(read + i, 0));
            assert(out[2 * i + 1] == sig(read + i, 1));
        }
        read += 500;
        fill(in, written, 500);
        written += uac_fifo_write(&f, in, 500);
    }
    assert(f.corr_ppm == 0 && f.underruns == 0);
}

/* Running dry gives silence, counts one underrun and waits for the prefill again */
static void underrun_gives_silence_then_refills(void)
{
    uac_fifo_t f;
    uac_fifo_init(&f, ring, CAPACITY, 100, 100, MAX_PPM);
    int16_t in[2 * 100], out[2 * 300];
    fill(in, 0, 100);
    uac_fifo_write(&f, in, 100);
    size_t got = uac_fifo_read(&f, out, 300);
    assert(got > 90 && got < 100);   /* the last frame is kept as interpolation look-ahead */
    for (size_t i = got; i < 300; i++) assert(out[2 * i] == 0 && out[2 * i + 1] == 0);
    assert(f.underruns == 1 && !f.running);
    fill(in, 100, 50);
    uac_fifo_write(&f, in, 50);
    assert(uac_fifo_read(&f, out, 10) == 0);   /* below the prefill again */
}

/* A full FIFO drops the newest frames and counts them */
static void overflow_drops_newest(void)
{
    uac_fifo_t f;
    uac_fifo_init(&f, ring, 64, 16, 16, MAX_PPM);
    int16_t in[2 * 100];
    fill(in, 0, 100);
    assert(uac_fifo_write(&f, in, 100) == 64);
    assert(atomic_load(&f.overflow_frames) == 36);
    assert(uac_fifo_level(&f) == 64);
    assert(uac_fifo_write(&f, in, 1) == 0);
}

/* Reset empties the FIFO and requires the prefill again */
static void reset_drops_everything(void)
{
    uac_fifo_t f;
    uac_fifo_init(&f, ring, CAPACITY, 100, 100, MAX_PPM);
    int16_t in[2 * 200], out[2 * 10];
    fill(in, 0, 200);
    uac_fifo_write(&f, in, 200);
    assert(uac_fifo_read(&f, out, 10) == 10);
    uac_fifo_reset(&f);
    assert(uac_fifo_level(&f) == 0 && !f.running);
    assert(uac_fifo_read(&f, out, 10) == 0);
}

/* Deterministic pseudo-random numbers for the jitter model */
static uint32_t rng = 12345;
static uint32_t next_rand(void)
{
    rng = rng * 1103515245u + 12345u;
    return rng >> 16;
}

typedef struct {
    uint32_t underruns, overflow, min_level, max_level;
    double avg_corr;   /* mean correction over the last minute, ppm */
} sim_result_t;

/* Plays `seconds` of audio from a host running `drift_ppm` faster than the device (negative = slower).
 * jitter: the host's packets arrive in bursts of up to 3 ms (as when the PC's USB stack batches them). */
static sim_result_t simulate(unsigned rate, int drift_ppm, bool jitter, unsigned seconds)
{
    uac_fifo_t f;
    uac_fifo_init(&f, ring, CAPACITY, TARGET, PREFILL, MAX_PPM);
    static int16_t packet[2 * 1024], block[2 * BLOCK];
    sim_result_t r = {.min_level = UINT32_MAX};
    const uint64_t steps = (uint64_t)seconds * 8000;       /* 125 us microframes */
    const double host_per_step = rate * (1.0 + drift_ppm / 1e6) / 8000.0;
    const double dev_per_step = rate / 8000.0;
    double host_acc = 0, dev_acc = 0, corr_sum = 0;
    uint32_t dma = 0;                 /* frames queued in the DAC's DMA ring */
    uint32_t pending = 0;             /* host frames held back by the jitter model */
    unsigned burst = 0;
    uint64_t corr_n = 0;
    for (uint64_t s = 0; s < steps; s++) {
        /* Host: whole frames due in this microframe (44.1 kHz gives 5 or 6) */
        host_acc += host_per_step;
        uint32_t n = (uint32_t)host_acc;
        host_acc -= n;
        pending += n;
        if (jitter && burst == 0) burst = 1 + next_rand() % 24;   /* hold 1..24 microframes (up to 3 ms), then deliver at once */
        if (!jitter || --burst == 0) {
            fill(packet, 0, pending);
            uac_fifo_write(&f, packet, pending);
            pending = 0;
        }
        /* DAC: plays at the device clock (silence if the DMA ring is empty) */
        dev_acc += dev_per_step;
        uint32_t played = (uint32_t)dev_acc;
        dev_acc -= played;
        dma = dma > played ? dma - played : 0;
        /* Audio task: tops the DMA ring up block by block, as output_write() returns once there is room */
        while (dma + BLOCK <= DMA_FRAMES) {
            uac_fifo_read(&f, block, BLOCK);
            dma += BLOCK;
        }
        uint32_t level = uac_fifo_level(&f);
        if (s > 5 * 8000) {   /* ignore the start-up transient */
            if (level < r.min_level) r.min_level = level;
            if (level > r.max_level) r.max_level = level;
        }
        if (s + 60 * 8000 >= steps && s % 40 == 0) {   /* last minute, every 5 ms */
            corr_sum += f.corr_ppm;
            corr_n++;
        }
    }
    r.underruns = f.underruns;
    r.overflow = atomic_load(&f.overflow_frames);
    r.avg_corr = corr_n ? corr_sum / corr_n : 0;
    return r;
}

/* Ten simulated minutes at several drifts: no dropout or overflow after start-up, the level stays well
 * inside the FIFO, and the correction settles on the actual drift */
static void tracks_clock_drift(void)
{
    const int drifts[] = {-1000, -500, -100, 0, 100, 500, 1000};
    const unsigned rates[] = {48000, 44100};
    for (size_t ri = 0; ri < 2; ri++) {
        for (size_t di = 0; di < sizeof(drifts) / sizeof(drifts[0]); di++) {
            for (int jitter = 0; jitter < 2; jitter++) {
                sim_result_t r = simulate(rates[ri], drifts[di], jitter, 600);
                printf("  %u Hz %+5d ppm%s: level %u..%u, correction %+.0f ppm, underruns %u, dropped %u\n",
                       rates[ri], drifts[di], jitter ? " jitter" : "       ", r.min_level, r.max_level, r.avg_corr,
                       r.underruns, r.overflow);
                fflush(stdout);   /* keep the line if an assert below aborts */
                assert(r.underruns == 0);
                assert(r.overflow == 0);
                assert(r.min_level > 200 && r.max_level < CAPACITY - 1024);
                assert(r.avg_corr > drifts[di] - 60 && r.avg_corr < drifts[di] + 60);
            }
        }
    }
}

/* Volume mapping: ends of the range, monotonic, and a stable round trip for knob levels */
static void maps_volume(void)
{
    assert(uac_db256_to_percent(UAC_VOL_MIN_DB256) == 0);
    assert(uac_db256_to_percent(UAC_VOL_MIN_DB256 - 256) == 0);
    assert(uac_db256_to_percent(0) == 100);
    assert(uac_db256_to_percent(256) == 100);
    assert(uac_percent_to_db256(0) == UAC_VOL_MIN_DB256);
    assert(uac_percent_to_db256(100) == 0);
    assert(uac_percent_to_db256(1) == UAC_VOL_MIN_DB256);   /* below the range: clamped */
    int last = -1;
    for (int db = UAC_VOL_MIN_DB256; db <= 0; db += UAC_VOL_RES_DB256) {
        int p = uac_db256_to_percent(db);
        assert(p >= last);
        last = p;
    }
    for (int p = 4; p <= 100; p++) {
        int db = uac_percent_to_db256(p);
        assert(db % UAC_VOL_RES_DB256 == 0);
        assert(uac_db256_to_percent(db) == p);
    }
    assert(uac_percent_to_db256(50) == -3088);   /* 40*log10(0.5) = -12.04 dB -> -12.0625 dB in 1/16 dB steps */
}

int main(void)
{
    waits_for_prefill();
    passes_samples_through_at_target();
    underrun_gives_silence_then_refills();
    overflow_drops_newest();
    reset_drops_everything();
    maps_volume();
    tracks_clock_drift();
    puts("uac_core_test: all passed");
    return 0;
}
