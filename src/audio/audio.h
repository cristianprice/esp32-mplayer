#pragma once

#include <stdbool.h>
#include "esp_err.h"

typedef enum {
    AUDIO_IDLE, AUDIO_LOADING, AUDIO_PLAYING, AUDIO_PAUSED, AUDIO_FINISHED, AUDIO_ERROR
} audio_state_t;

esp_err_t audio_init(void);
bool audio_is_mp3(const char *name);
esp_err_t audio_play(const char *path, unsigned *track_id);
void audio_stop(void);
void audio_pause(bool pause);
audio_state_t audio_state(void);
unsigned audio_elapsed_seconds(void);
int audio_volume(void);
int audio_adjust_volume(int detents);
