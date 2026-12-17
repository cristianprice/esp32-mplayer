#pragma once

#include <stdint.h>
#include <stdio.h>

typedef struct {
    uint16_t width;
    uint16_t height;
    uint16_t *pixels;
} audio_art_t;

/* Worker-side: load the first usable cover and position the file at the audio stream. */
void audio_art_load(FILE *file, unsigned track_id);
void audio_art_clear(void);

/* The returned pixels remain valid until the caller releases its reference. */
const audio_art_t *audio_art_acquire(unsigned track_id);
void audio_art_release(const audio_art_t *art);
