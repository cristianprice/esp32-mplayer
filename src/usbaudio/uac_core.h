#pragma once
/*
 * Platform-independent core of the USB sound card (no ESP-IDF, no TinyUSB), so it can be tested on the host
 * (tests/uac_core_test.c):
 *
 *  - uac_fifo_t: the jitter/drift FIFO between the USB packets and the audio output. The PC sends samples
 *    paced by its own clock (one packet per USB (micro)frame); the DAC or the Bluetooth link consumes them
 *    paced by the device's clock. The two clocks never match exactly (typically 10..300 ppm apart), so a plain
 *    FIFO would slowly run empty or full. The reader therefore resamples by a tiny adjustable ratio (linear
 *    interpolation, at most +-max_ppm) chosen from how full the FIFO is: fuller than the target means the PC
 *    is faster, so read slightly faster, and vice versa. This is the "adaptive" isochronous model of the USB
 *    audio spec: the device adapts to the host, so no feedback endpoint is needed.
 *  - Volume mapping between the UAC2 feature-unit volume (1/256 dB) and the player's 0..100 % volume.
 *
 * Threading: single producer (the USB interrupt, uac_fifo_write) and single consumer (the audio task, every
 * other uac_fifo_* call). The two frame counters are C11 atomics with release/acquire ordering, so no lock is
 * needed and the writer never blocks. Memory: the sample buffer is passed in by the caller (PSRAM on the
 * device); the struct itself is small.
 */
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int16_t *buf;              /* capacity * 2 samples (interleaved L/R), owned by the caller */
    uint32_t capacity;         /* frames; must be a power of two */
    atomic_uint_least32_t wr;  /* frames ever written (producer only); wraps, differences stay valid */
    atomic_uint_least32_t rd;  /* frames ever consumed (consumer only) */
    uint32_t target;           /* fill level the controller steers towards, frames */
    uint32_t prefill;          /* level needed before playing (again), frames */
    int32_t max_ppm;           /* largest rate correction, parts per million */
    /* consumer state */
    bool running;              /* false while (re)filling up to `prefill` */
    uint32_t phase;            /* fractional read position between rd and rd + 1, Q16 */
    int32_t avg_q8;            /* smoothed fill level, frames in Q8 */
    int32_t corr_ppm;          /* correction used by the last read (diagnostics, UI) */
    uint32_t underruns;        /* times the FIFO ran dry while playing */
    atomic_uint_least32_t overflow_frames;   /* frames the writer had to drop (FIFO full) */
} uac_fifo_t;

/* Sets up an empty FIFO over buf (capacity frames, a power of two). The reader waits for `prefill` frames
 * before it outputs audio, then keeps the level near `target`, correcting the rate by at most max_ppm. */
void uac_fifo_init(uac_fifo_t *f, int16_t *buf, uint32_t capacity, uint32_t target, uint32_t prefill,
                   int32_t max_ppm);

/* Producer: appends up to n stereo frames. If they do not all fit, the newest ones are dropped and counted
 * in overflow_frames. Returns the number of frames stored. Safe to call from an interrupt. */
size_t uac_fifo_write(uac_fifo_t *f, const int16_t *frames, size_t n);

/* Consumer: fills out with exactly n stereo frames. While prefilling, or after running dry, the missing
 * frames are silence. Returns the number of frames that carried real audio. */
size_t uac_fifo_read(uac_fifo_t *f, int16_t *out, size_t n);

/* Consumer: drops everything queued and goes back to prefilling (stream restart, sample-rate change). */
void uac_fifo_reset(uac_fifo_t *f);

/* Frames currently queued (either side may call it; the value is a snapshot). */
uint32_t uac_fifo_level(uac_fifo_t *f);

/* Volume range advertised to the host, in 1/256 dB (UAC2 feature unit, 5.2.5.7.2). The player's gain law is
 * (percent/100)^2, i.e. 40*log10(percent/100) dB, so -60 dB is about 3 % and 0 dB is 100 %. The 1/16 dB
 * step keeps percent -> dB -> percent exact from 4 % up (the knob uses 5 % steps). */
#define UAC_VOL_MIN_DB256   (-60 * 256)
#define UAC_VOL_MAX_DB256   0
#define UAC_VOL_RES_DB256   16

/* Host volume (1/256 dB) -> player volume in percent. The minimum (and below) means 0 %. */
int uac_db256_to_percent(int db256);
/* Player volume in percent -> host volume (1/256 dB), rounded to UAC_VOL_RES_DB256 and clamped to the range. */
int uac_percent_to_db256(int percent);
