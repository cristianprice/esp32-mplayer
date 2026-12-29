/* Host test for src/video/avi.c. Run through tests/avi_test.sh, which makes the clips with ffmpeg and the
 * reference packet lists (*.csv: pts_time,size,pos) with ffprobe, then calls this program with their folder.
 *
 * Checks: header fields (frame period, stream numbers, WAVEFORMATEX of PCM / MP3 / AAC / 8-bit PCM); every
 * audio and video chunk (data offset and size) against ffprobe; the audio chunk times against ffprobe's pts;
 * that video chunks are whole JPEG pictures; a file without audio; a file cut short; not-an-AVI; a synthetic
 * OpenDML file (several RIFF parts, built in memory); with a second argument "big", a real ffmpeg-made
 * OpenDML file over 1 GB (big.avi) against ffprobe. */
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

/* ---------------------------------------------------------------- synthetic OpenDML file
 * Built chunk by chunk in memory so every corner of the multi-RIFF layout is covered: JUNK before 'movi',
 * odd chunk sizes (padding), 'rec ' groups and 'ix##' index chunks inside 'movi', an 'idx1' between the first
 * RIFF and the first 'AVIX', an 'AVIX' list without 'movi', and a last 'AVIX' cut off in the middle of a chunk.
 * The expected chunk lists are recorded while writing. */

static uint8_t fb[8192];
static size_t fl;
typedef struct { uint64_t off; uint32_t size; } want_t;
static want_t want_v[32], want_a[32];
static unsigned n_v, n_a;

static void put(const void *p, size_t n) { memcpy(fb + fl, p, n); fl += n; }
static void put32(uint32_t v) { uint8_t b[4] = {v, v >> 8, v >> 16, v >> 24}; put(b, 4); }
static void put16(uint16_t v) { uint8_t b[2] = {v, v >> 8}; put(b, 2); }

/* Opens a RIFF or LIST; returns where its size goes, for end_list() */
static size_t begin_list(const char *id, const char *type)
{
    put(id, 4);
    size_t at = fl;
    put32(0);
    put(type, 4);
    return at;
}

static void end_list(size_t at)
{
    uint32_t size = (uint32_t)(fl - at - 4);
    fb[at] = size; fb[at + 1] = size >> 8; fb[at + 2] = size >> 16; fb[at + 3] = size >> 24;
}

/* A chunk of `size` filler bytes, padded to even; recorded in `w` (if given) as an expected stream chunk */
static void chunk(const char *id, uint32_t size, want_t *w, unsigned *n)
{
    put(id, 4);
    put32(size);
    if (w) w[(*n)++] = (want_t){fl, size};
    for (uint32_t i = 0; i < size; i++) fb[fl++] = (uint8_t)(i * 31 + 7);
    if (size & 1) fb[fl++] = 0;
}

/* Writes the file; returns its length (the last chunk is cut off, so the last whole chunks are expected) */
static size_t build_opendml(void)
{
    fl = n_v = n_a = 0;
    size_t riff = begin_list("RIFF", "AVI ");
    size_t hdrl = begin_list("LIST", "hdrl");
    put("avih", 4); put32(56); put32(40000); for (int i = 0; i < 13; i++) put32(0);   /* 25 fps */
    size_t strl = begin_list("LIST", "strl");
    put("strh", 4); put32(56); put("vids", 4); put("MJPG", 4);
    put32(0); put16(0); put16(0); put32(0); put32(1); put32(25); put32(0); put32(0); put32(0); put32(0); put32(0);
    put32(0); put32(0);
    put("strf", 4); put32(40); put32(40); put32(360); put32(360); put16(1); put16(24); put("MJPG", 4);
    for (int i = 0; i < 5; i++) put32(0);
    chunk("JUNK", 24, NULL, NULL);         /* where ffmpeg reserves the 'indx' super index */
    end_list(strl);
    strl = begin_list("LIST", "strl");
    /* PCM, mono, 8 kHz, 16-bit: scale 2 / rate 16000 with sample size 2, i.e. 2 bytes = 1/8000 s */
    put("strh", 4); put32(56); put("auds", 4); put32(0);
    put32(0); put16(0); put16(0); put32(0); put32(2); put32(16000); put32(0); put32(0); put32(0); put32(0); put32(2);
    put32(0); put32(0);
    put("strf", 4); put32(16); put16(1); put16(1); put32(8000); put32(16000); put16(2); put16(16);
    end_list(strl);
    end_list(hdrl);
    chunk("JUNK", 5, NULL, NULL);          /* odd size: padded */
    size_t movi = begin_list("LIST", "movi");
    chunk("00dc", 3, want_v, &n_v);
    chunk("01wb", 4, want_a, &n_a);
    chunk("ix00", 16, NULL, NULL);
    size_t rec = begin_list("LIST", "rec ");
    chunk("00dc", 2, want_v, &n_v);
    chunk("01wb", 6, want_a, &n_a);
    end_list(rec);
    chunk("00dc", 0, want_v, &n_v);        /* empty: "repeat the previous picture" */
    end_list(movi);
    chunk("idx1", 32, NULL, NULL);
    end_list(riff);

    riff = begin_list("RIFF", "AVIX");
    chunk("JUNK", 7, NULL, NULL);
    movi = begin_list("LIST", "movi");
    chunk("00dc", 5, want_v, &n_v);
    chunk("01wb", 8, want_a, &n_a);
    chunk("ix01", 8, NULL, NULL);
    end_list(movi);
    end_list(riff);

    riff = begin_list("RIFF", "AVIX");     /* no 'movi' in this one: skipped */
    chunk("JUNK", 4, NULL, NULL);
    end_list(riff);

    riff = begin_list("RIFF", "AVIX");
    movi = begin_list("LIST", "movi");
    chunk("00db", 4, want_v, &n_v);        /* uncompressed frame id: also a picture */
    chunk("01wb", 2, want_a, &n_a);
    chunk("00dc", 9, NULL, NULL);          /* cut off below */
    end_list(movi);
    end_list(riff);
    return fl - 6;                         /* the file ends inside the last picture */
}

static int mem_read_at(void *ctx, uint64_t off, void *buf, size_t len)
{
    const avi_io_t *io = ctx;
    if (off > io->size || len > io->size - off) return -1;
    memcpy(buf, fb + off, len);
    return 0;
}

static int fail_read_at(void *ctx, uint64_t off, void *buf, size_t len)
{
    (void)ctx; (void)off; (void)buf; (void)len;
    return -1;
}

static void walk_expect(const avi_info_t *info, const avi_io_t *io, int stream, const char *type, const want_t *w,
                        unsigned n)
{
    avi_iter_t it;
    avi_chunk_t c;
    avi_iter_init(&it, info, io, stream, type);
    for (unsigned i = 0; i < n; i++) {
        int r = avi_iter_next(&it, &c);
        if (r != 1 || c.offset != w[i].off || c.size != w[i].size) {
            fprintf(stderr, "opendml %s chunk %u: got r=%d off %llu size %u, want off %llu size %u\n", type, i, r,
                    (unsigned long long)c.offset, c.size, (unsigned long long)w[i].off, w[i].size);
            exit(1);
        }
    }
    assert(avi_iter_next(&it, &c) == 0);
    assert(avi_iter_next(&it, &c) == 0);   /* stays at the end */
}

static void opendml_synthetic(void)
{
    avi_io_t io;
    io.size = build_opendml();
    io.read_at = mem_read_at;
    io.ctx = &io;
    avi_info_t info;
    assert(avi_parse(&info, &io) == AVI_OK);
    assert(info.frame_us == 40000 && info.video.present && info.audio.present && info.audio.stream == 1);
    assert(info.riff_end > info.movi_end && info.riff_end < io.size);

    /* The parts themselves: the 'AVIX' without 'movi' is skipped, the last one is clamped to the file */
    avi_segment_t s1, s2, s3;
    assert(avi_next_segment(&io, info.riff_end, &s1) == 1 && s1.movi_start == want_v[3].off - 8);
    assert(avi_next_segment(&io, s1.riff_end, &s2) == 1 && s2.movi_end == io.size && s2.riff_end == io.size);
    assert(avi_next_segment(&io, s2.riff_end, &s3) == 0);
    assert(avi_next_segment(&io, 12, &s3) == 0);   /* not at an 'AVIX' header */

    assert(n_v == 5 && n_a == 4);
    walk_expect(&info, &io, 0, "dc", want_v, n_v);
    walk_expect(&info, &io, 1, "wb", want_a, n_a);

    /* Audio time keeps counting across the parts: 2 bytes per sample at 8 kHz */
    uint64_t bytes = 0;
    for (unsigned i = 0; i < n_a; i++) bytes += want_a[i].size;
    assert(avi_audio_time_us(&info, n_a, bytes) == (int64_t)(bytes / 2 * 1000000 / 8000));

    /* A file that ends between the first 'AVIX' header and its 'movi': no further part */
    avi_io_t cut = io;
    cut.size = s1.movi_start - 1;
    cut.ctx = &cut;
    avi_segment_t s;
    assert(avi_next_segment(&cut, info.riff_end, &s) == 0);
    /* A read error while looking for the next part is reported as such, and by the walker too */
    cut = io;
    cut.read_at = fail_read_at;
    assert(avi_next_segment(&cut, info.riff_end, &s) == -1);
    avi_iter_t it;
    avi_chunk_t c;
    avi_iter_init(&it, &info, &cut, 0, "dc");
    it.pos = it.end;                       /* at the end of the first 'movi' */
    assert(avi_iter_next(&it, &c) == -1);
    printf("opendml (synthetic): %u pictures and %u sound chunks over 3 RIFF parts\n", n_v, n_a);
}

/* A real OpenDML file over 1 GB made by ffmpeg (only with AVI_BIG=1, see avi_test.sh): every chunk of both
 * streams, in all RIFF parts, against ffprobe's packet list */
static void opendml_big(void)
{
    avi_io_t io;
    avi_info_t info;
    FILE *fp = open_clip("big.avi", &io, &info, AVI_OK);
    assert(io.size > (1u << 30) && info.riff_end < io.size);   /* really more than one RIFF list */
    avi_segment_t seg;
    unsigned parts = 1;
    for (uint64_t at = info.riff_end; avi_next_segment(&io, at, &seg) == 1; at = seg.riff_end) parts++;
    unsigned v = compare("big.avi", &io, &info, info.video.stream, "dc", "big.avi.v.csv", false, false);
    unsigned a = compare("big.avi", &io, &info, info.audio.stream, "wb", "big.avi.a.csv", true, false);
    printf("big.avi: %llu MB, %u RIFF parts, %u pictures, %u sound chunks\n",
           (unsigned long long)(io.size >> 20), parts, v, a);
    assert(parts >= 2);
    fclose(fp);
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
    assert(argc == 2 || argc == 3);
    dir = argv[1];
    timing();
    opendml_synthetic();
    if (argc == 3 && !strcmp(argv[2], "big")) opendml_big();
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
