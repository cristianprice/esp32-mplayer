/* Host test for src/video/mp4.c. Run through tests/mp4_test.sh, which makes the clips with ffmpeg and the
 * reference packet lists (*.csv) with ffprobe, then calls this program with the folder holding them.
 *
 * Checks: frame count, offset, size and duration of every sample against ffprobe; that every video sample is a
 * whole JPEG picture (FFD8 ... FFD9); same pictures whether the index is first or last; MOV and MP4 sample
 * entries; the AAC track description and its edit list (priming offset, mp4_time_us); PCM tracks walked in
 * runs (mp4_iter_next_run) against the per-sample walk, little- and big-endian; MP3 in MP4; rejection of
 * H.264/H.265/MPEG-4; 64-bit chunk offsets and largesize boxes (a > 4 GB sparse file rebuilt from a clip);
 * truncated and damaged files. */
#define _FILE_OFFSET_BITS 64
#define _GNU_SOURCE   /* memmem */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include "mp4.h"

#define MAX_SAMPLES 4096   /* samples kept per walk for comparison */

static const char *dir;

static int file_read_at(void *ctx, uint64_t off, void *buf, size_t len)
{
    FILE *fp = ctx;
    if (fseeko(fp, (off_t)off, SEEK_SET)) return -1;
    return fread(buf, 1, len, fp) == len ? 0 : -1;
}

static char *path(const char *name)
{
    static char p[2][512];
    static int k;
    k ^= 1;
    snprintf(p[k], sizeof(p[k]), "%s/%s", dir, name);
    return p[k];
}

static FILE *open_io(const char *name, mp4_io_t *io)
{
    FILE *fp = fopen(path(name), "rb");
    if (!fp) return NULL;
    fseeko(fp, 0, SEEK_END);
    io->size = (uint64_t)ftello(fp);
    io->read_at = file_read_at;
    io->ctx = fp;
    return fp;
}

/* Opens a clip that must parse with result want */
static FILE *open_clip(const char *name, mp4_file_t *f, mp4_err_t want)
{
    mp4_io_t io;
    FILE *fp = open_io(name, &io);
    assert(fp);
    mp4_err_t e = mp4_open(f, &io);
    if (e != want) {
        fprintf(stderr, "%s: got %s, want %s\n", name, mp4_err_str(e), mp4_err_str(want));
        exit(1);
    }
    return fp;
}

typedef struct {
    uint32_t n;
    uint64_t pos[MAX_SAMPLES];
    uint32_t size[MAX_SAMPLES];
    uint32_t dur[MAX_SAMPLES];
    uint32_t sum[MAX_SAMPLES];   /* checksum of the sample's bytes */
} samples_t;

static uint32_t checksum(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

/* Walks every sample of tr; for video, also reads each one and checks it is a whole JPEG picture */
static void walk(const mp4_file_t *f, const mp4_track_t *tr, bool jpeg, samples_t *out)
{
    static uint8_t buf[1 << 20];
    mp4_iter_t it;
    mp4_sample_t s;
    uint64_t dts = 0;
    int r;
    assert(mp4_iter_init(&it, &f->io, tr) == MP4_OK);
    out->n = 0;
    while ((r = mp4_iter_next(&it, &s)) == 1) {
        assert(s.index == out->n);
        assert(s.dts == dts);
        dts += s.duration;
        assert(s.size <= sizeof(buf));
        assert(f->io.read_at(f->io.ctx, s.offset, buf, s.size) == 0);
        if (jpeg) {
            assert(s.size > 4 && buf[0] == 0xFF && buf[1] == 0xD8);
            assert(buf[s.size - 2] == 0xFF && buf[s.size - 1] == 0xD9);
        }
        if (out->n < MAX_SAMPLES) {     /* PCM tracks have one "sample" per audio frame: count, don't keep */
            out->pos[out->n] = s.offset;
            out->size[out->n] = s.size;
            out->dur[out->n] = s.duration;
            out->sum[out->n] = checksum(buf, s.size);
        }
        out->n++;
    }
    assert(r == 0);
    mp4_iter_free(&it);
}

/* Compares a walk with ffprobe's packet list (lines "duration,size,pos[,side data...]") */
static void check_against_ffprobe(const samples_t *s, const char *csv)
{
    FILE *fp = fopen(path(csv), "r");
    assert(fp);
    char line[256];
    uint32_t n = 0;
    while (fgets(line, sizeof(line), fp)) {
        unsigned dur, size;
        unsigned long long pos;
        if (sscanf(line, "%u,%u,%llu", &dur, &size, &pos) != 3) continue;
        assert(n < s->n && n < MAX_SAMPLES);
        if (s->pos[n] != pos || s->size[n] != size || s->dur[n] != dur) {
            fprintf(stderr, "%s sample %u: got pos %llu size %u dur %u, ffprobe %llu %u %u\n", csv, n,
                    (unsigned long long)s->pos[n], s->size[n], s->dur[n], pos, size, dur);
            exit(1);
        }
        n++;
    }
    fclose(fp);
    assert(n == s->n);
}

static samples_t end_v, other;

/* 360x360 at 15 fps for 2 s; ffmpeg uses a 15360 Hz timescale, so each frame lasts 1024 units */
static void check_mjpeg_clip(const char *name, const char *csv, const char *fourcc, samples_t *out)
{
    mp4_file_t f;
    FILE *fp = open_clip(name, &f, MP4_OK);
    const mp4_track_t *v = &f.video;
    assert(v->codec == MP4_CODEC_MJPEG && !strcmp(v->fourcc, fourcc));
    assert(!strcmp(v->codec_name, "Motion-JPEG"));
    assert(v->width == 360 && v->height == 360);
    assert(v->sample_count == 30 && v->timescale == 15360);
    walk(&f, v, true, out);
    assert(out->n == 30);
    for (uint32_t i = 0; i < out->n; i++) assert(out->dur[i] == 1024);
    check_against_ffprobe(out, csv);
    fclose(fp);
}

static void same_pictures(const samples_t *a, const samples_t *b)
{
    assert(a->n == b->n);
    for (uint32_t i = 0; i < a->n; i++) assert(a->size[i] == b->size[i] && a->sum[i] == b->sum[i]);
}

static void aac_track(void)
{
    mp4_file_t f;
    FILE *fp = open_clip("aac.mp4", &f, MP4_OK);
    const mp4_track_t *a = &f.audio;
    assert(a->present && a->codec == MP4_CODEC_AAC && !strcmp(a->fourcc, "mp4a"));
    assert(a->object_type == 0x40 && !strcmp(a->codec_name, "AAC"));
    assert(a->sample_rate == 44100 && a->channels == 1 && a->timescale == 44100);
    /* AudioSpecificConfig: AAC-LC (2), 44.1 kHz (index 4), 1 channel -> 00010 0100 0001 000 = 0x12 0x08 */
    assert(a->dsi_len >= 2 && a->dsi[0] == 0x12 && a->dsi[1] == 0x08);   /* ffmpeg may append an SBR sync extension */
    assert(a->track_id != f.video.track_id);
    walk(&f, a, false, &other);
    assert(other.n > 80 && other.dur[0] == 1024);   /* one AAC frame = 1024 samples (the last may be shorter) */
    check_against_ffprobe(&other, "aac.a.csv");
    walk(&f, &f.video, true, &other);
    check_against_ffprobe(&other, "aac.v.csv");
    fclose(fp);
}

/* Walks a PCM track with mp4_iter_next_run() in runs of at most max bytes and checks the runs cover exactly the
 * same bytes and time as the per-sample walk: contiguous inside a chunk, frame-aligned, no run over max. */
static void pcm_runs(const mp4_file_t *f, const mp4_track_t *a, uint32_t max)
{
    mp4_iter_t one, run;
    mp4_sample_t s, r;
    assert(mp4_iter_init(&one, &f->io, a) == MP4_OK && mp4_iter_init(&run, &f->io, a) == MP4_OK);
    uint32_t runs = 0, samples = 0;
    int k;
    while ((k = mp4_iter_next_run(&run, &r, max)) == 1) {
        assert(r.size % a->sample_size == 0 && (r.size <= max || r.size == a->sample_size));
        uint32_t n = r.size / a->sample_size;
        uint64_t dur = 0;
        for (uint32_t i = 0; i < n; i++) {
            assert(mp4_iter_next(&one, &s) == 1);
            if (i == 0) assert(s.offset == r.offset && s.dts == r.dts && s.index == r.index);
            assert(s.offset == r.offset + (uint64_t)i * a->sample_size);
            dur += s.duration;
        }
        assert(dur == r.duration);
        samples += n;
        runs++;
    }
    assert(k == 0 && mp4_iter_next(&one, &s) == 0);
    assert(samples == a->sample_count && (max < 2 * a->sample_size || runs < samples / 10));
    mp4_iter_free(&one);
    mp4_iter_free(&run);
}

static void pcm_track(void)
{
    mp4_file_t f;
    FILE *fp = open_clip("pcm.mov", &f, MP4_OK);
    const mp4_track_t *a = &f.audio;
    assert(a->present && a->codec == MP4_CODEC_PCM && !strcmp(a->fourcc, "sowt"));
    assert(a->bits == 16 && a->channels == 1 && a->sample_rate == 44100 && !a->big_endian);
    walk(&f, a, false, &other);
    assert(other.n == a->sample_count && a->sample_size);   /* PCM: constant size, one entry per audio frame */
    assert(a->sample_size == a->channels * a->bits / 8);    /* ... the size of one frame (what video.c expects) */
    pcm_runs(&f, a, 4410);                                  /* 50 ms runs, as the player queues them */
    pcm_runs(&f, a, 1);                                     /* degenerate: one sample per run */
    /* 2 s of 44.1 kHz in the track timescale (44100) */
    assert(a->timescale == 44100 && a->sample_count >= 88200 && a->sample_count < 88200 + 2048);
    fclose(fp);

    /* Big-endian PCM ('twos'), stereo */
    fp = open_clip("twos.mov", &f, MP4_OK);
    a = &f.audio;
    assert(a->codec == MP4_CODEC_PCM && !strcmp(a->fourcc, "twos") && a->big_endian);
    assert(a->bits == 16 && a->channels == 2 && a->sample_size == 4);
    pcm_runs(&f, a, 8820);
    fclose(fp);
}

/* MP3 in MP4 ('mp4a' with object type 0x6B) and the AAC track's edit list (encoder priming) */
static void mp3_and_edits(void)
{
    mp4_file_t f;
    FILE *fp = open_clip("mp3.mp4", &f, MP4_OK);
    assert(f.audio.present && f.audio.codec == MP4_CODEC_MP3 && !strcmp(f.audio.codec_name, "MP3"));
    walk(&f, &f.audio, false, &other);
    assert(other.n > 50 && other.dur[0] == 1152);           /* one MPEG-1 layer III frame per sample */
    fclose(fp);

    fp = open_clip("aac.mp4", &f, MP4_OK);
    /* ffmpeg: the first 1024 AAC samples are priming, skipped by the edit list; the video starts at 0 */
    printf("aac.mp4 audio edit_start %lld, delay %llu; video edit_start %lld\n", (long long)f.audio.edit_start,
           (unsigned long long)f.audio.edit_delay, (long long)f.video.edit_start);
    assert(f.audio.edit_start == 1024 && f.audio.edit_delay == 0 && f.video.edit_start == 0);
    assert(mp4_time_us(&f, &f.audio, 0) == -1024LL * 1000000 / 44100);
    assert(mp4_time_us(&f, &f.audio, 1024) == 0);
    assert(mp4_time_us(&f, &f.video, 1024) == 1000000 / 15);   /* frame 1 at 15 fps (timescale 15360) */
    fclose(fp);
}

static void rejected(const char *name, mp4_codec_t codec, const char *codec_name)
{
    mp4_io_t io;
    FILE *fp = open_io(name, &io);
    if (!fp) return;                                         /* encoder missing on this host */
    mp4_file_t f;
    assert(mp4_open(&f, &io) == MP4_ERR_CODEC);
    assert(f.video.present && f.video.codec == codec && !strcmp(f.video.codec_name, codec_name));
    fclose(fp);
}

/* ---- 64-bit offsets: rebuilds end.mp4 as a > 4 GB sparse file with a largesize 'free' box in front of the
 * data and 'co64' chunk offsets, then checks it yields the same pictures at offsets shifted past 4 GB. */

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, v >> 32); wr32(p + 4, (uint32_t)v); }

/* Copies the boxes in in[0..n) to out (returns bytes written), descending into the containers that lead to
 * 'stco' and replacing each 'stco' by a 'co64' with every offset plus shift. */
static size_t rewrite(const uint8_t *in, size_t n, uint8_t *out, uint64_t shift)
{
    size_t o = 0;
    for (size_t i = 0; i + 8 <= n;) {
        uint32_t size = rd32(in + i);
        const uint8_t *t = in + i + 4;
        if (!memcmp(t, "moov", 4) || !memcmp(t, "trak", 4) || !memcmp(t, "mdia", 4) || !memcmp(t, "minf", 4) ||
            !memcmp(t, "stbl", 4)) {
            size_t len = 8 + rewrite(in + i + 8, size - 8, out + o + 8, shift);
            wr32(out + o, (uint32_t)len);
            memcpy(out + o + 4, t, 4);
            o += len;
        } else if (!memcmp(t, "stco", 4)) {
            uint32_t count = rd32(in + i + 12);
            wr32(out + o, 16 + count * 8);
            memcpy(out + o + 4, "co64", 4);
            memcpy(out + o + 8, in + i + 8, 8);              /* version/flags, entry count */
            for (uint32_t k = 0; k < count; k++) wr64(out + o + 16 + k * 8, rd32(in + i + 16 + k * 4) + shift);
            o += 16 + count * 8;
        } else {
            memcpy(out + o, in + i, size);
            o += size;
        }
        i += size;
    }
    return o;
}

static void co64_largesize(void)
{
    const uint64_t gap = 5ULL << 30;                         /* 5 GB of nothing (sparse) */
    FILE *in = fopen(path("end.mp4"), "rb");
    assert(in);
    fseek(in, 0, SEEK_END);
    size_t n = (size_t)ftell(in);
    uint8_t *src = malloc(n), *moov = malloc(2 * n);
    fseek(in, 0, SEEK_SET);
    assert(fread(src, 1, n, in) == n);
    fclose(in);

    /* end.mp4 is ftyp, free, mdat, moov: find moov and the end of ftyp */
    size_t ftyp_end = rd32(src), moov_at = 0;
    for (size_t i = 0; i < n; i += rd32(src + i)) {
        if (!memcmp(src + i + 4, "moov", 4)) moov_at = i;
    }
    assert(!memcmp(src + 4, "ftyp", 4) && moov_at);

    FILE *out = fopen(path("big.mp4"), "wb");
    assert(out);
    uint8_t hdr[16];
    wr32(hdr, 1);                                            /* size 1: the 64-bit largesize follows */
    memcpy(hdr + 4, "free", 4);
    wr64(hdr + 8, 16 + gap);
    fwrite(src, 1, ftyp_end, out);
    fwrite(hdr, 1, 16, out);
    fseeko(out, (off_t)(ftyp_end + 16 + gap), SEEK_SET);
    uint64_t shift = 16 + gap;                               /* everything after ftyp moves by this much */
    fwrite(src + ftyp_end, 1, moov_at - ftyp_end, out);
    size_t len = rewrite(src + moov_at, n - moov_at, moov, shift);
    fwrite(moov, 1, len, out);
    fclose(out);

    mp4_file_t f;
    FILE *fp = open_clip("big.mp4", &f, MP4_OK);
    assert(f.video.co64 && f.io.size > gap);
    walk(&f, &f.video, true, &other);
    same_pictures(&end_v, &other);
    for (uint32_t i = 0; i < other.n; i++) assert(other.pos[i] == end_v.pos[i] + shift);
    fclose(fp);
    remove(path("big.mp4"));
    free(src);
    free(moov);
}

/* ---- damaged files */

static void write_part(const char *from, const char *to, size_t len)
{
    FILE *in = fopen(path(from), "rb"), *out = fopen(path(to), "wb");
    assert(in && out);
    uint8_t *b = malloc(len);
    assert(fread(b, 1, len, in) == len);
    fwrite(b, 1, len, out);
    fclose(in);
    fclose(out);
    free(b);
}

static void damaged(void)
{
    mp4_file_t f;
    FILE *fp;

    /* Index first, data cut in half: plays the pictures that are complete, then ends */
    write_part("fast.mp4", "cut.mp4", (size_t)(end_v.pos[15] + end_v.size[15] / 2) + 2000);
    fp = open_clip("cut.mp4", &f, MP4_OK);
    walk(&f, &f.video, true, &other);
    assert(other.n > 0 && other.n < 30);
    fclose(fp);

    /* Index last and cut off: nothing to play */
    write_part("end.mp4", "cut.mp4", 100000);
    fclose(open_clip("cut.mp4", &f, MP4_ERR_FORMAT));

    /* Not an MP4 at all */
    FILE *o = fopen(path("junk.mp4"), "wb");
    for (int i = 0; i < 5000; i++) fputc((i * 7919) & 0xFF, o);
    fclose(o);
    fclose(open_clip("junk.mp4", &f, MP4_ERR_FORMAT));

    /* A sample-size table claiming far more entries than its box holds */
    FILE *in = fopen(path("fast.mp4"), "rb");
    static uint8_t b[1 << 20];
    size_t n = fread(b, 1, sizeof(b), in);
    fclose(in);
    uint8_t *p = memmem(b, n, "stsz", 4);
    assert(p);
    wr32(p + 12, 0x10000000);                                /* sample_count */
    o = fopen(path("bad.mp4"), "wb");
    fwrite(b, 1, n, o);
    fclose(o);
    fclose(open_clip("bad.mp4", &f, MP4_ERR_FORMAT));
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    dir = argv[1];
    check_mjpeg_clip("end.mp4", "end.v.csv", "mp4v", &end_v);
    check_mjpeg_clip("fast.mp4", "fast.v.csv", "mp4v", &other);
    same_pictures(&end_v, &other);
    assert(other.pos[0] > end_v.pos[0]);   /* faststart: the index sits before the data */
    check_mjpeg_clip("clip.mov", "clip.v.csv", "jpeg", &other);
    same_pictures(&end_v, &other);

    mp4_file_t f;
    fclose(open_clip("end.mp4", &f, MP4_OK));
    assert(f.video.object_type == 0x6C && !f.audio.present);

    aac_track();
    pcm_track();
    mp3_and_edits();
    rejected("h264.mp4", MP4_CODEC_H264, "H.264");
    rejected("h265.mp4", MP4_CODEC_H265, "H.265");
    rejected("mpeg4.mp4", MP4_CODEC_MPEG4, "MPEG-4 video");
    co64_largesize();
    damaged();
    printf("mp4_test (window %d bytes): ok\n", MP4_WIN_BYTES);
    return 0;
}
