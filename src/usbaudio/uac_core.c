/* Drift FIFO and volume mapping of the USB sound card. See uac_core.h. Plain C11, no ESP-IDF. */
#include <math.h>
#include <string.h>
#include "uac_core.h"

/* The smoothed level follows the real one with a time constant of 2^AVG_SHIFT reads (16 x ~5 ms = 80 ms):
 * long enough to ignore USB packet jitter and Bluetooth's bursty draining, short enough to react to a real
 * rate difference within a second. */
#define AVG_SHIFT 4

void uac_fifo_init(uac_fifo_t *f, int16_t *buf, uint32_t capacity, uint32_t target, uint32_t prefill,
                   int32_t max_ppm)
{
    memset(f, 0, sizeof(*f));
    f->buf = buf;
    f->capacity = capacity;
    f->target = target;
    f->prefill = prefill;
    f->max_ppm = max_ppm;
    atomic_init(&f->wr, 0);
    atomic_init(&f->rd, 0);
    atomic_init(&f->overflow_frames, 0);
}

size_t uac_fifo_write(uac_fifo_t *f, const int16_t *frames, size_t n)
{
    uint32_t wr = atomic_load_explicit(&f->wr, memory_order_relaxed);   /* only this side writes wr */
    uint32_t rd = atomic_load_explicit(&f->rd, memory_order_acquire);
    uint32_t room = f->capacity - (wr - rd);
    if (n > room) {
        atomic_fetch_add_explicit(&f->overflow_frames, (uint32_t)(n - room), memory_order_relaxed);
        n = room;
    }
    /* Copy in at most two pieces: up to the end of the ring, then from its start */
    uint32_t pos = wr & (f->capacity - 1);
    size_t first = f->capacity - pos;
    if (first > n) first = n;
    memcpy(&f->buf[2 * pos], frames, first * 2 * sizeof(int16_t));
    if (n > first) memcpy(f->buf, &frames[2 * first], (n - first) * 2 * sizeof(int16_t));
    /* Release: the samples must be visible before the reader sees the new count */
    atomic_store_explicit(&f->wr, wr + (uint32_t)n, memory_order_release);
    return n;
}

uint32_t uac_fifo_level(uac_fifo_t *f)
{
    uint32_t wr = atomic_load_explicit(&f->wr, memory_order_acquire);
    uint32_t rd = atomic_load_explicit(&f->rd, memory_order_acquire);
    return wr - rd;
}

void uac_fifo_reset(uac_fifo_t *f)
{
    atomic_store_explicit(&f->rd, atomic_load_explicit(&f->wr, memory_order_acquire), memory_order_release);
    f->running = false;
    f->phase = 0;
    f->corr_ppm = 0;
}

/* Rate correction for the current smoothed level: proportional, full scale (max_ppm) when the level is half
 * the target away from it. The steady-state offset this leaves is harmless: with 300 ppm of drift and 0.2 %
 * full scale it is 15 % of half the target. */
static int32_t correction_ppm(const uac_fifo_t *f)
{
    int64_t error = ((int64_t)f->avg_q8 - ((int64_t)f->target << 8));   /* frames, Q8 */
    int64_t half = (int64_t)(f->target / 2) << 8;
    if (half <= 0) return 0;
    int64_t ppm = error * f->max_ppm / half;
    if (ppm > f->max_ppm) ppm = f->max_ppm;
    if (ppm < -f->max_ppm) ppm = -f->max_ppm;
    return (int32_t)ppm;
}

size_t uac_fifo_read(uac_fifo_t *f, int16_t *out, size_t n)
{
    uint32_t wr = atomic_load_explicit(&f->wr, memory_order_acquire);
    uint32_t rd = atomic_load_explicit(&f->rd, memory_order_relaxed);   /* only this side writes rd */
    uint32_t level = wr - rd;

    if (!f->running) {
        if (level < f->prefill) {
            memset(out, 0, n * 2 * sizeof(int16_t));
            return 0;
        }
        /* Start from the prefilled level, so the controller does not see a jump from zero */
        f->running = true;
        f->phase = 0;
        f->avg_q8 = (int32_t)(level << 8);
    }

    f->avg_q8 += ((int32_t)(level << 8) - f->avg_q8) >> AVG_SHIFT;
    f->corr_ppm = correction_ppm(f);
    /* Input frames consumed per output frame, Q16: 1.0 plus the correction */
    const uint32_t step = (uint32_t)(65536 + (int32_t)((int64_t)f->corr_ppm * 65536 / 1000000));

    const uint32_t mask = f->capacity - 1;
    size_t done = 0;
    for (; done < n; done++) {
        /* Interpolating needs the frame after the read position too */
        if (wr - rd < 2) {
            f->underruns++;
            f->running = false;   /* refill to `prefill` before playing on: one gap instead of crackling */
            break;
        }
        const int16_t *a = &f->buf[2 * (rd & mask)];
        const int16_t *b = &f->buf[2 * ((rd + 1) & mask)];
        int64_t frac = f->phase;   /* 64-bit: a sample difference (17 bits) times Q16 overflows 32 bits */
        out[2 * done] = (int16_t)(a[0] + (((b[0] - a[0]) * frac) >> 16));
        out[2 * done + 1] = (int16_t)(a[1] + (((b[1] - a[1]) * frac) >> 16));
        f->phase += step;
        rd += f->phase >> 16;
        f->phase &= 0xFFFF;
    }
    if (done < n) memset(&out[2 * done], 0, (n - done) * 2 * sizeof(int16_t));
    /* Release: the writer may reuse the space only after the samples were read */
    atomic_store_explicit(&f->rd, rd, memory_order_release);
    return done;
}

int uac_db256_to_percent(int db256)
{
    if (db256 <= UAC_VOL_MIN_DB256) return 0;
    if (db256 >= UAC_VOL_MAX_DB256) return 100;
    /* Inverse of the player's gain law: gain = (p/100)^2 = 10^(dB/20)  =>  p = 100 * 10^(dB/40) */
    int p = (int)lround(100.0 * pow(10.0, db256 / 256.0 / 40.0));
    return p < 1 ? 1 : p;   /* above the minimum is never fully silent */
}

int uac_percent_to_db256(int percent)
{
    if (percent <= 0) return UAC_VOL_MIN_DB256;
    if (percent >= 100) return UAC_VOL_MAX_DB256;
    double db256 = 40.0 * log10(percent / 100.0) * 256.0;
    long steps = lround(db256 / UAC_VOL_RES_DB256);
    int v = (int)(steps * UAC_VOL_RES_DB256);
    return v < UAC_VOL_MIN_DB256 ? UAC_VOL_MIN_DB256 : v;
}
