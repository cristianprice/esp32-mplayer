#pragma once
/*
 * Internet radio stream source: downloads an HTTP/HTTPS (Icecast/Shoutcast) audio stream into a PSRAM ring
 * buffer from its own task, strips the ICY metadata blocks out of the audio and keeps the latest song title.
 *
 * One stream at a time. The reader is the audio task (audio.c), which is also the only caller of
 * stream_start()/stream_stop(); the UI only queries the status and title. Dropped connections are retried;
 * after several attempts in a row without any audio the stream is reported as failed.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/* Bytes the player buffers before it starts (or resumes after running dry): ~3 s at 128 kbit/s */
#define STREAM_PREBUFFER (48 * 1024)

/* Audio format of the stream, from its Content-Type (or the URL extension when the server does not say) */
typedef enum { STREAM_FMT_MP3, STREAM_FMT_AAC, STREAM_FMT_OGG, STREAM_FMT_FLAC } stream_format_t;

typedef enum {
    STREAM_IDLE,         /* nothing started */
    STREAM_CONNECTING,   /* first connection in progress */
    STREAM_RUNNING,      /* connected at least once: format known, audio flowing (or reconnecting) */
    STREAM_FAILED,       /* gave up: unreachable, not audio, or too many failed reconnects */
} stream_status_t;

/* Starts downloading url (stopping any previous stream first). Returns at once; follow stream_status(). */
esp_err_t stream_start(const char *url);
/* Stops the download. Returns at once; the old connection is torn down in the background. */
void stream_stop(void);
stream_status_t stream_status(void);
/* Format of the running stream; only meaningful once stream_status() is STREAM_RUNNING. */
stream_format_t stream_format(void);
/* Copies up to n buffered audio bytes into buf, waiting at most timeout_ms for the first byte.
 * Returns the number of bytes copied (0 if nothing arrived in time or no stream is running). */
size_t stream_read(void *buf, size_t n, uint32_t timeout_ms);
/* Bytes waiting in the ring buffer, and the buffer size (for a fill gauge). */
size_t stream_buffered(void);
size_t stream_capacity(void);
/* Latest "StreamTitle" from the ICY metadata ("" if none yet). */
void stream_title(char *out, size_t n);
