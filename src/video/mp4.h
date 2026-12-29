#pragma once
/*
 * MP4 / MOV (ISO base media file format, ISO/IEC 14496-12) demuxer: finds the video and audio tracks and walks
 * their sample tables, so the player can read each compressed sample straight from the file by offset.
 *
 * Only the 'moov' box is parsed; 'mdat' (the media data) is skipped by its size, so files with the index at
 * the end (the ffmpeg default, no "-movflags +faststart") work as well. Box sizes and chunk offsets are 64-bit
 * (largesize boxes, 'co64'). Fragmented files ('moof') are refused.
 *
 * Memory: the sample tables are not loaded. A track only remembers where its tables are in the file; an
 * iterator (mp4_iter_t) keeps a small window of each table (MP4_WIN_BYTES) and refills it as playback moves
 * on, so a two-hour file costs the same few KB as a two-second one. The windows go to PSRAM on the device.
 *
 * No ESP-IDF dependency besides the PSRAM allocation (under ESP_PLATFORM): all file access goes through
 * mp4_io_t, so the parser is host-tested (tests/mp4_test.sh). Not thread-safe: one iterator per task, and a file may be shared by several
 * iterators only if their reads are serialised by the caller.
 *
 * Video playback (src/video/video.c) accepts Motion-JPEG tracks only: 'jpeg' / 'mjpa' (QuickTime .mov) or
 * 'mp4v' whose decoder config says JPEG (what ffmpeg writes into .mp4). Other video codecs are recognised and
 * named (mp4_track_t.codec_name) so the UI can say why a file cannot play. The audio track (AAC, MP3, PCM) is
 * played as the video's sound track (src/audio/av_audio.c), timed through the edit list (mp4_time_us()).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Bytes of each table window an iterator keeps (4 tables per iterator). Tests shrink it to exercise refills. */
#ifndef MP4_WIN_BYTES
#define MP4_WIN_BYTES 2048
#endif

#define MP4_MAX_DSI 64   /* bytes of codec setup kept (AAC AudioSpecificConfig is 2-5 bytes) */

/* File access: reads exactly len bytes at off into buf, returns 0 on success, -1 on error or short read.
 * size is the file length in bytes. */
typedef struct {
    int (*read_at)(void *ctx, uint64_t off, void *buf, size_t len);
    void *ctx;
    uint64_t size;
} mp4_io_t;

typedef enum {
    MP4_OK = 0,
    MP4_ERR_IO,            /* read failed */
    MP4_ERR_FORMAT,        /* not an MP4/MOV, or a damaged box */
    MP4_ERR_NO_VIDEO,      /* no video track */
    MP4_ERR_CODEC,         /* video track uses a codec we cannot decode (see codec_name) */
    MP4_ERR_FRAGMENTED,    /* fragmented MP4 ('moof' boxes): sample tables are not in 'moov' */
    MP4_ERR_NO_MEM,
} mp4_err_t;

/* Codec of a track, from its sample description ('stsd'). */
typedef enum {
    MP4_CODEC_NONE = 0,
    MP4_CODEC_MJPEG,       /* 'jpeg', 'mjpa', or 'mp4v' with objectTypeIndication 0x6C */
    MP4_CODEC_MJPEG_B,     /* 'mjpb': Motion-JPEG format B has no JPEG markers, the hardware cannot decode it */
    MP4_CODEC_H264,        /* 'avc1', 'avc3' */
    MP4_CODEC_H265,        /* 'hvc1', 'hev1' */
    MP4_CODEC_MPEG4,       /* 'mp4v' MPEG-4 Part 2 (DivX-like) and other mp4v object types */
    MP4_CODEC_OTHER_VIDEO, /* anything else (AV1, VP9, ProRes...) */
    MP4_CODEC_AAC,         /* 'mp4a' with objectTypeIndication 0x40/0x66-0x68 */
    MP4_CODEC_MP3,         /* 'mp4a' with objectTypeIndication 0x69/0x6B, or '.mp3' */
    MP4_CODEC_PCM,         /* 'sowt' (little-endian), 'twos' (big-endian), 'lpcm', 'ipcm', 'raw ' */
    MP4_CODEC_OTHER_AUDIO,
} mp4_codec_t;

/* Where a track's sample tables are in the file (box payload offset after version/flags, entry count). */
typedef struct {
    uint64_t off;
    uint32_t count;
} mp4_table_t;

typedef struct {
    bool present;
    uint32_t track_id;
    mp4_codec_t codec;
    char fourcc[5];          /* sample entry type, e.g. "jpeg", "mp4v", "mp4a" */
    const char *codec_name;  /* human readable, e.g. "H.264" */
    uint8_t object_type;     /* 'esds' objectTypeIndication (0 when there is none) */
    uint32_t timescale;      /* units per second of the sample times ('mdhd') */
    uint64_t duration;       /* in timescale units ('mdhd') */
    uint32_t sample_count;   /* from 'stsz' */
    uint32_t sample_size;    /* 'stsz' constant size, or 0 when the per-sample table is used */

    /* video */
    uint16_t width, height;

    /* audio */
    uint16_t channels;
    uint16_t bits;           /* PCM sample size (from the sample entry; 16 for compressed codecs) */
    uint32_t sample_rate;
    bool big_endian;         /* PCM byte order ('twos', and 'lpcm'/'ipcm' unless flagged little-endian) */
    uint8_t dsi[MP4_MAX_DSI];/* decoder specific info (AAC AudioSpecificConfig) */
    uint8_t dsi_len;

    /* edit list ('edts' > 'elst'): presentation starts at media time edit_start (track units) after an empty
     * edit of edit_delay (movie timescale units). For AAC, ffmpeg writes edit_start = 1024 (encoder priming):
     * those decoded samples come before time 0. Only the first non-empty edit is used. */
    int64_t edit_start;
    uint64_t edit_delay;

    mp4_table_t stts;        /* time-to-sample: (count, delta) runs */
    mp4_table_t stsc;        /* sample-to-chunk: (first_chunk, samples_per_chunk, desc_index) runs */
    mp4_table_t stsz;        /* per-sample sizes (absent when sample_size != 0) */
    mp4_table_t stco;        /* chunk offsets */
    bool co64;               /* chunk offsets are 64-bit ('co64' instead of 'stco') */
} mp4_track_t;

typedef struct {
    mp4_io_t io;
    uint32_t movie_timescale;
    mp4_track_t video;       /* first video track */
    mp4_track_t audio;       /* first audio track: the video's sound */
} mp4_file_t;

/* One sample as returned by mp4_iter_next(). */
typedef struct {
    uint32_t index;          /* 0-based sample number */
    uint64_t offset;         /* file offset of its bytes */
    uint32_t size;           /* bytes (0 is legal: "repeat the previous picture") */
    uint64_t dts;            /* decode time in track timescale units, from the start of the track */
    uint32_t duration;       /* in track timescale units */
} mp4_sample_t;

/* One cached window of a table. */
typedef struct {
    const mp4_table_t *t;
    uint8_t esize;           /* bytes per entry */
    uint32_t first;          /* index of the first entry in buf */
    uint32_t n;              /* entries in buf */
    uint8_t *buf;            /* MP4_WIN_BYTES */
} mp4_win_t;

/* Walks a track's samples in decode order. All state is here, so several iterators (video, audio) can walk
 * the same file independently. */
typedef struct {
    const mp4_io_t *io;
    const mp4_track_t *tr;
    mp4_win_t stts, stsc, stsz, stco;
    uint32_t sample;         /* next sample index */
    uint32_t chunk;          /* 0-based chunk of the next sample */
    uint32_t left_in_chunk;  /* samples still to come in that chunk */
    uint64_t pos;            /* file offset of the next sample */
    uint32_t stsc_i;         /* current 'stsc' run */
    uint32_t stts_i, stts_left, stts_delta;
    uint64_t dts;
} mp4_iter_t;

/* Parses the file's 'moov' and fills *f. Returns MP4_OK when a decodable (Motion-JPEG) video track was
 * found; MP4_ERR_CODEC when the video uses another codec (f->video is still filled: codec_name says which);
 * MP4_ERR_NO_VIDEO when there is no video track (f->audio may still be valid); other errors for unreadable
 * or broken files. *io is copied. */
mp4_err_t mp4_open(mp4_file_t *f, const mp4_io_t *io);

/* Short English text for an error, for logs and the UI. */
const char *mp4_err_str(mp4_err_t e);

/* Prepares *it to walk tr's samples from the first one. Allocates the table windows (PSRAM on the device);
 * free them with mp4_iter_free(). io must stay valid while the iterator is used. */
mp4_err_t mp4_iter_init(mp4_iter_t *it, const mp4_io_t *io, const mp4_track_t *tr);

/* Gives the next sample. Returns 1 with *s filled, 0 after the last sample, -1 on a read error or a table
 * that contradicts itself. */
int mp4_iter_next(mp4_iter_t *it, mp4_sample_t *s);

/* Like mp4_iter_next(), but for tracks with a constant sample size (PCM, one "sample" per audio frame) it
 * returns a run of consecutive samples of the same chunk as one, at most max_bytes long (at least one
 * sample): offset/dts of the first, size and duration of them all. Other tracks get one sample per call. */
int mp4_iter_next_run(mp4_iter_t *it, mp4_sample_t *s, uint32_t max_bytes);

/* Presentation time in microseconds of a decode time of the track, after its edit list (see edit_start).
 * Negative for samples before the presentation start (AAC priming). */
int64_t mp4_time_us(const mp4_file_t *f, const mp4_track_t *tr, uint64_t dts);

/* Frees the table windows. Safe on a zeroed or already freed iterator. */
void mp4_iter_free(mp4_iter_t *it);
