#pragma once
/*
 * Spectrum visualiser feed: taps the decoded PCM on its way to the output and analyses it on a task of its own.
 *
 * - viz_tap() is called by the audio task (output.c) for every chunk, before the volume is applied, so the bars
 *   do not depend on the knob. It costs a mono mix into a PSRAM ring and never waits; while the visualiser is
 *   not running it returns at once. The ring overwrites old samples, so a slow analysis only skips frames.
 * - The analysis task (low priority, PSRAM stack) wakes ~25 times a second while running, takes the newest
 *   SPECTRUM_N samples (delayed by what is still queued in the DAC DMA or the Bluetooth buffer, so the bars
 *   match what is heard), runs spectrum.c and publishes the bars. It parks on a task notification while
 *   stopped, so it costs nothing then.
 * - The UI starts/stops it (viz_start/viz_stop, counted, LVGL task only) and reads the bars with viz_get().
 *
 * Works the same for files, radio and the alarm, and for the DAC and Bluetooth: all of them pass through
 * output_write().
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "spectrum.h"

#define VIZ_BANDS SPECTRUM_BANDS

/* Bars for drawing, 0..255 */
typedef struct {
    uint8_t level[VIZ_BANDS];
    uint8_t peak[VIZ_BANDS];
} viz_bars_t;

/* Audio task only: offers a chunk of 16-bit stereo PCM at `rate` Hz. `delay_frames` is how much audio (at
 * `rate`) is queued downstream and not heard yet. Returns at once if the visualiser is stopped. */
void viz_tap(const int16_t *stereo, size_t frames, unsigned rate, size_t delay_frames);

/* Start / stop the analysis. Counted: each viz_start() needs one viz_stop(). LVGL task only. The first start
 * allocates the ring and the analysis state in PSRAM (~56 KB with the task stack, kept for good) and creates the task; if that
 * fails the visualiser just stays at zero. */
void viz_start(void);
void viz_stop(void);

/* Latest bars (all zero while stopped). Any task. */
void viz_get(viz_bars_t *bars);

/* Analysis cost: average and worst time per frame in microseconds since the last call, and the frame count.
 * For the periodic diagnostic log. */
void viz_take_stats(unsigned *avg_us, unsigned *max_us, unsigned *frames);
