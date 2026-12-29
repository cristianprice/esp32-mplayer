#pragma once
/*
 * Audio output of the audio task: 16-bit stereo PCM goes either to the onboard DAC (I2S, PCM5100A) or to the
 * connected Bluetooth headphones/speaker (bt.h, A2DP source).
 *
 * The route is chosen on every write: Bluetooth while a sink is connected and its audio stream is running,
 * otherwise the DAC. So playback carries on through a connect or a disconnect without stopping; the switch
 * only costs the chunk being written. For Bluetooth the PCM is resampled to 44.1 kHz (SBC) and queued in
 * bt.c's PSRAM buffer; a full buffer makes output_write() wait, which paces the decoder like the I2S DMA
 * does for the DAC. The DAC is muted (XSMT low) and its I2S channel stopped while Bluetooth plays.
 *
 * Volume is applied here: the knob level squared for the DAC (and for sinks without AVRCP absolute volume);
 * unity gain for sinks that set the volume themselves, which then get the level over AVRCP (bt.c).
 *
 * Only the audio task calls these functions.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/* Once at start-up, before Bluetooth starts (it creates the DAC channel, whose DMA memory is scarce later).\n * should_stop() returns true when the current playback must end (a new request). */
void output_init(bool (*should_stop)(void));
/* Starts the output for PCM at `rate` Hz. Opens the DAC (or prepares Bluetooth) right away. */
esp_err_t output_open(unsigned rate);
/* Plays `frames` stereo frames. pcm is unity gain and is scaled in place by the volume. Returns an error only
 * if the DAC failed; returns early (ESP_OK) when should_stop() becomes true. */
esp_err_t output_write(int16_t *pcm, size_t frames);
/* Pause on/off: mutes the DAC, or holds the Bluetooth buffer (the sink gets silence and the queued audio
 * resumes from where it stopped). */
void output_pause(bool pause);
/* After the last write of a stream that played to its end: lets the DAC play out its DMA buffers. Audio
 * queued for Bluetooth keeps playing on its own (the next track follows it without a gap). */
void output_finish(void);
/* Ends the output: mutes and stops the DAC. discard drops audio still queued for Bluetooth (stop, skip). */
void output_close(bool discard);
/* True if the last write went to Bluetooth. */
bool output_is_bluetooth(void);
/* Estimated time from the end of the last output_write() to that audio being heard: the DAC's DMA ring, or
 * bt.c's buffer plus the Bluetooth sink latency. For the video audio clock (av_audio.c). */
uint32_t output_delay_us(void);
