/* Host test for src/video/avi.c. Run through tests/avi_test.sh, which makes the clips with ffmpeg and the
 * reference packet lists (*.csv: pts_time,size,pos) with ffprobe, then calls this program with their folder.
 *
 * Checks: header fields (frame period, stream numbers, WAVEFORMATEX of PCM / MP3 / AAC / 8-bit PCM); every
 * audio and video chunk (data offset and size) against ffprobe; the audio chunk times against ffprobe's pts;
 * that video chunks are whole JPEG pictures; a file without audio; a file cut short; not-an-AVI. */
#define _FILE_OFFSET_BITS 64
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "avi.h"

static const char *dir;

static int file_read_at(void *ctx, uint64_t off, void *buf, size_t len)
{
    FILE *fp = ctx;
    if (fseeko(fp, (off_t)off, SEEK_SET)) return -1;
    return fread(buf, 1, len, fp) == len ? 0 : -1;
}

static FILE *open_clip(const char *name, avi_io_t *io, avi_info_t *info, avi_err_t want)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    FILE *fp = fopen(p, "rb");
    assert(fp);
    fseeko(fp, 0, SEEK_END);
    io->size = (uint64_t)ftello(fp);
    io->read_at = file_read_at;
    io->ctx = fp;
    avi_err_t e = avi_parse(info, io);
    if (e != want) {
        fprintf(stderr, "%s: avi_parse gave %d, want %d\n", name, e, want);
        exit(1);
    }
    return fp;
}

/* Walks one stream and compares with ffprobe's list (for AVI, ffprobe's pos is the chunk's data offset, past
 * the 8-byte header). For audio, also compares the chunk times (within 1 ms; ffprobe prints 6 decimals). */
static unsigned compare(const char *name, const avi_io_t *io, const avi_info_t *info, int stream, const char *type,
                        const char *csv, bool audio, bool jpeg)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, csv);
    FILE *ref = fopen(p, "r");
    assert(ref);
    avi_iter_t it;
    avi_iter_init(&it, info, io, stream, type);
    avi_chunk_t c;
    char line[256];
    unsigned n = 0;
    uint64_t chunks = 0, bytes = 0;
    while (fgets(line, sizeof(line), ref)) {
        double pts;
        unsigned size;
        unsigned long long pos;
        if (sscanf(line, "%lf,%u,%llu", &pts, &size, &pos) != 3) continue;
        /* Empty chunks ("repeat the previous picture") are returned by the walker but not listed by ffprobe */
        int r;
        while ((r = avi_iter_next(&it, &c)) == 1 && c.size == 0) {
        }
        if (r != 1 || c.offset != pos || c.size != size) {
            fprintf(stderr, "%s %s chunk %u: got r=%d off %llu size %u, ffprobe pos %llu size %u\n", name, type, n,
                    r, (unsigned long long)c.offset, c.size, pos, size);
            exit(1);
        }
        if (audio) {
            int64_t us = avi_audio_time_us(info, chunks, bytes);
            if (llabs(us - (int64_t)(pts * 1e6 + 0.5)) > 1000) {
                fprintf(stderr, "%s audio chunk %u: time %lld us, ffprobe %.6f s\n", name, n, (long long)us, pts);
                exit(1);
            }
            chunks++;
            bytes += c.size;
        }
        if (jpeg && c.size) {
            uint8_t h[2], t[2];
            assert(io->read_at(io->ctx, c.offset, h, 2) == 0 && io->read_at(io->ctx, c.offset + c.size - 2, t, 2) == 0);
            assert(h[0] == 0xFF && h[1] == 0xD8 && t[0] == 0xFF && t[1] == 0xD9);
        }
        n++;
    }
    fclose(ref);
    int r;
    while ((r = avi_iter_next(&it, &c)) == 1 && c.size == 0) {
    }
    assert(r == 0);                        /* nothing after ffprobe's last packet */
    return n;
}

/* A clip with MJPEG video (stream 0, 15 fps, 2 s) and an audio stream (1) */
static void clip(const char *name, uint16_t tag, uint16_t channels, uint16_t bits)
{
    avi_io_t io;
    avi_info_t info;
    FILE *fp = open_clip(name, &io, &info, AVI_OK);
    assert(info.frame_us == 66666 || info.frame_us == 66667);
    assert(info.video.present && info.video.stream == 0 && !strcmp(info.video_fourcc, "MJPG"));
    assert(info.video.scale == 1 && info.video.rate == 15);
    assert(info.audio.present && info.audio.stream == 1);
    assert(info.format_tag == tag && info.channels == channels && info.sample_rate == 44100);
    if (bits) assert(info.bits == bits);
    assert(info.movi_start > 12 && info.movi_end <= io.size);

    char csv[256];
    snprintf(csv, sizeof(csv), "%s.v.csv", name);
    unsigned v = compare(name, &io, &info, 0, "dc", csv, false, true);
    assert(v == 30);
    snprintf(csv, sizeof(csv), "%s.a.csv", name);
    unsigned a = compare(name, &io, &info, 1, "wb", csv, true, false);
    assert(a > 10);
    printf("%s: tag 0x%04x, %u ch, %u bit, scale %u rate %u sample_size %u, %u audio chunks, extra %u bytes\n",
           name, info.format_tag, info.channels, info.bits, info.audio.scale, info.audio.rate,
           info.audio.sample_size, a, info.extra_len);
    if (tag == AVI_WAVE_AAC) {
        /* AudioSpecificConfig: AAC-LC (2), 44.1 kHz (index 4), mono -> 0x12 0x08 */
        assert(info.extra_len >= 2 && info.extra[0] == 0x12 && info.extra[1] == 0x08);
    }
    fclose(fp);
}

static void no_audio(void)
{
    avi_io_t io;
    avi_info_t info;
    FILE *fp = open_clip("silent.avi", &io, &info, AVI_OK);
    assert(info.video.present && !info.audio.present);
    fclose(fp);
}

/* The first half of a file: the header parses, the walker stops at the last whole chunk */
static void cut(void)
{
    char a[512], b[512];
    snprintf(a, sizeof(a), "%s/mp3.avi", dir);
    snprintf(b, sizeof(b), "%s/cut.avi", dir);
    FILE *in = fopen(a, "rb"), *out = fopen(b, "wb");
    assert(in && out);
    fseek(in, 0, SEEK_END);
    long n = ftell(in) / 2;
    fseek(in, 0, SEEK_SET);
    char *buf = malloc(n);
    assert(fread(buf, 1, n, in) == (size_t)n);
    fwrite(buf, 1, n, out);
    fclose(in);
    fclose(out);
    free(buf);

    avi_io_t io;
    avi_info_t info;
    FILE *fp = open_clip("cut.avi", &io, &info, AVI_OK);
    assert(info.movi_end == io.size);
    avi_iter_t it;
    avi_chunk_t c;
    unsigned k = 0;
    avi_iter_init(&it, &info, &io, 1, "wb");
    while (avi_iter_next(&it, &c) == 1) {
        assert(c.offset + c.size <= io.size);
        k++;
    }
    assert(k > 5);
    fclose(fp);
}

static void junk(void)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/junk.avi", dir);
    FILE *o = fopen(p, "wb");
    for (int i = 0; i < 3000; i++) fputc((i * 7919) & 0xFF, o);
    fclose(o);
    avi_io_t io;
    avi_info_t info;
    fclose(open_clip("junk.avi", &io, &info, AVI_ERR_FORMAT));
}

/* avi_audio_time_us from the header fields alone */
static void timing(void)
{
    avi_info_t i;
    memset(&i, 0, sizeof(i));
    i.audio.scale = 1152;                    /* MP3 as ffmpeg writes it: one frame per chunk */
    i.audio.rate = 44100;
    assert(avi_audio_time_us(&i, 100, 12345) == 100LL * 1152 * 1000000 / 44100);
    i.audio.scale = 4;                       /* PCM: block align 4, bytes count */
    i.audio.rate = 176400;
    i.audio.sample_size = 4;
    assert(avi_audio_time_us(&i, 3, 176400) == 1000000);
    i.audio.start = 44100;                   /* start delay in samples */
    assert(avi_audio_time_us(&i, 0, 0) == 44100LL * 4 * 1000000 / 176400);
    i.audio.scale = 0;                       /* broken header: byte rate */
    i.avg_bytes = 1000;
    assert(avi_audio_time_us(&i, 0, 500) == 500000);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    dir = argv[1];
    timing();
    clip("pcm.avi", AVI_WAVE_PCM, 2, 16);
    clip("u8.avi", AVI_WAVE_PCM, 1, 8);
    clip("mp3.avi", AVI_WAVE_MP3, 1, 0);
    clip("aac.avi", AVI_WAVE_AAC, 1, 0);
    no_audio();
    cut();
    junk();
    printf("avi_test: ok\n");
    return 0;
}
