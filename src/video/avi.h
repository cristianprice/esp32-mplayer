#pragma once
/*
 * AVI (RIFF 'AVI ') header parser and stream chunk iterator.
 *
 * avi_parse() walks the header list ('hdrl'): the main header ('avih'), then one stream list ('strl') per
 * stream with its header ('strh': type, time base, start, sample size) and format ('strf': BITMAPINFOHEADER
 * for video, WAVEFORMATEX for audio). It stops at the 'movi' list, whose chunks hold the stream data in
 * file order: '##dc'/'##db' pictures and '##wb' audio, '##' being the stream number in two decimal digits.
 *
 * avi_iter_next() walks the 'movi' chunks of one stream (it steps into 'rec ' groups and over everything
 * else by size), so the player can read the audio of a file with its own reader position, independent of
 * the picture reader. Only chunk headers are read; the data is read by the caller at the returned offset.
 * The 'idx1' index is not needed for that and is ignored. OpenDML files over 1 GB ('AVIX' extensions) play
 * up to the end of the first 'movi' list.
 *
 * Timing (AVI spec, 'strh'): a stream's samples last dwScale / dwRate seconds. With dwSampleSize == 0 every
 * chunk is one sample (video frames, VBR audio such as MP3 as written by ffmpeg); otherwise a chunk holds
 * size / dwSampleSize samples (PCM, CBR audio). avi_audio_time_us() turns a chunk position into a time.
 *
 * No ESP-IDF dependency: file access goes through avi_io_t, so the parser is host-tested
 * (tests/avi_test.sh). Not thread-safe; an iterator is used by one task.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* File access: reads exactly len bytes at off into buf; 0 on success, -1 on error or short read. */
typedef struct {
    int (*read_at)(void *ctx, uint64_t off, void *buf, size_t len);
    void *ctx;
    uint64_t size;       /* file length in bytes */
} avi_io_t;

typedef enum {
    AVI_OK = 0,
    AVI_ERR_IO,          /* read failed */
    AVI_ERR_FORMAT,      /* not a RIFF AVI, or no 'movi' list */
} avi_err_t;

/* WAVEFORMATEX wFormatTag values the player knows (WAVE_FORMAT_EXTENSIBLE is resolved to its sub-format) */
#define AVI_WAVE_PCM  0x0001
#define AVI_WAVE_MP3  0x0055
#define AVI_WAVE_AAC  0x00FF   /* raw AAC frames, AudioSpecificConfig in the format's extra bytes (ffmpeg) */

#define AVI_MAX_EXTRA 32       /* bytes of WAVEFORMATEX extra data kept (AAC AudioSpecificConfig: 2-5) */

typedef struct {
    bool present;
    int stream;                /* stream number: the "##" in chunk ids */
    uint32_t scale, rate;      /* strh: samples last scale / rate seconds */
    uint32_t start;            /* strh: start delay in samples */
    uint32_t sample_size;      /* strh: 0 = one sample per chunk */
} avi_stream_t;

typedef struct {
    uint32_t frame_us;         /* avih: microseconds per frame (0 if missing) */
    uint64_t movi_start;       /* offset of the first chunk inside 'movi' */
    uint64_t movi_end;         /* offset just past the 'movi' list (clamped to the file size) */

    avi_stream_t video;        /* first video stream */
    char video_fourcc[5];      /* its compression (strf biCompression, or strh fccHandler), e.g. "MJPG" */

    avi_stream_t audio;        /* first audio stream */
    uint16_t format_tag;       /* WAVEFORMATEX */
    uint16_t channels;
    uint32_t sample_rate;
    uint32_t avg_bytes;        /* nAvgBytesPerSec */
    uint16_t block_align;
    uint16_t bits;
    uint8_t extra[AVI_MAX_EXTRA];
    uint8_t extra_len;
} avi_info_t;

/* Where a stream's chunk is: data offset (past the 8-byte chunk header) and size. */
typedef struct {
    uint64_t offset;
    uint32_t size;
} avi_chunk_t;

typedef struct {
    const avi_io_t *io;
    uint64_t pos;              /* next chunk header */
    uint64_t end;              /* end of 'movi' */
    char id[2];                /* stream number digits */
    char type[2];              /* "wb", or "dc" (which also accepts "db") */
} avi_iter_t;

/* Parses the header of an AVI file. Returns AVI_OK when the 'movi' list was found. */
avi_err_t avi_parse(avi_info_t *info, const avi_io_t *io);

/* Prepares *it to walk the chunks of `stream` whose id ends in type ("wb" audio, "dc" video). */
void avi_iter_init(avi_iter_t *it, const avi_info_t *info, const avi_io_t *io, int stream, const char *type);

/* Gives the next chunk of the stream. Returns 1 with *c filled, 0 at the end of 'movi', -1 on a read error. */
int avi_iter_next(avi_iter_t *it, avi_chunk_t *c);

/* Presentation time in microseconds of an audio chunk, given how many chunks and data bytes of the stream
 * came before it (see "Timing" above). The stream's start delay is included. */
int64_t avi_audio_time_us(const avi_info_t *info, uint64_t chunks_before, uint64_t bytes_before);
