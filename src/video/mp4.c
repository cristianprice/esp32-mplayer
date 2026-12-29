/* MP4 / MOV demuxer. See mp4.h.
 *
 * Box layout used here (ISO/IEC 14496-12; QuickTime File Format for the .mov variants):
 *   box        = size(32) type(32) [largesize(64) if size == 1] payload   (size == 0: up to the end of the parent)
 *   full box   = box whose payload starts with version(8) flags(24)
 *   moov > mvhd                       movie timescale
 *        > trak > tkhd                track id
 *               > mdia > mdhd         track timescale + duration
 *                      > hdlr         'vide' / 'soun'
 *                      > minf > stbl > stsd   sample description (codec, picture size, audio format)
 *                                    > stts   time-to-sample runs
 *                                    > stsc   sample-to-chunk runs
 *                                    > stsz   sample sizes
 *                                    > stco / co64   chunk offsets (32 / 64 bit)
 * A sample's file offset is the offset of its chunk plus the sizes of the samples before it in that chunk, so
 * the iterator walks stsc, stco and stsz together instead of building an offset per sample.
 *
 * Everything read from the file is untrusted: every child box must lie inside its parent, and every table's
 * entry count must fit in its box, so a damaged file fails with MP4_ERR_FORMAT instead of reading garbage.
 */
#include <stdlib.h>
#include <string.h>
#include "mp4.h"

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#define MP4_ALLOC(n) heap_caps_malloc(n, MALLOC_CAP_SPIRAM)   /* table windows are big-ish and not DMA'd */
#else
#define MP4_ALLOC(n) malloc(n)
#endif

_Static_assert(MP4_WIN_BYTES >= 12, "a table window must hold at least one 'stsc' entry");

#define ESDS_MAX 256   /* bytes of an 'esds' payload we look at (real ones are ~40) */

/* ------------------------------------------------------------------ helpers */

static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

static bool is_type(uint32_t t, const char *s) { return t == be32((const uint8_t *)s); }

typedef struct {
    uint32_t type;
    uint64_t start;    /* first byte of the box header */
    uint64_t body;     /* first byte of the payload */
    uint64_t end;      /* first byte after the box */
} box_t;

/* Reads the box header at *pos, which must lie before end (the end of the parent), and moves *pos past the
 * box. Returns 1 with *b filled, 0 when there is no further box (pos == end, or fewer than 8 bytes left, which
 * some muxers leave as padding), -1 on a read error, -2 when the box claims more room than the parent has. */
static int next_box(const mp4_io_t *io, uint64_t *pos, uint64_t end, box_t *b)
{
    uint8_t h[16];
    if (end - *pos < 8) return 0;
    if (io->read_at(io->ctx, *pos, h, 8)) return -1;
    uint64_t size = be32(h);
    uint64_t hdr = 8;
    if (size == 1) {                                  /* 64-bit largesize follows the type */
        if (end - *pos < 16 || io->read_at(io->ctx, *pos + 8, h + 8, 8)) return -1;
        size = be64(h + 8);
        hdr = 16;
    } else if (size == 0) {
        size = end - *pos;                            /* extends to the end of the parent (or file) */
    }
    if (size < hdr || size > end - *pos) return -2;
    b->type = be32(h + 4);
    b->start = *pos;
    b->body = *pos + hdr;
    b->end = *pos + size;
    *pos = b->end;
    return 1;
}

/* Reads len bytes at the start of a box payload, failing if the box is shorter. */
static int read_body(const mp4_io_t *io, const box_t *b, uint64_t skip, void *buf, size_t len)
{
    if (b->end - b->body < skip + len) return -1;
    return io->read_at(io->ctx, b->body + skip, buf, len);
}

/* Records a sample table. hdr is the bytes before the entries (version/flags + count, plus the constant sample
 * size for 'stsz'); the count field is the last 4 of them. Refuses counts that do not fit in the box. */
static mp4_err_t read_table(const mp4_io_t *io, const box_t *b, uint32_t hdr, uint32_t esize, mp4_table_t *t)
{
    uint8_t h[12];
    if (read_body(io, b, 0, h, hdr)) return MP4_ERR_FORMAT;
    t->count = be32(h + hdr - 4);
    t->off = b->body + hdr;
    if ((uint64_t)t->count * esize > b->end - t->off) return MP4_ERR_FORMAT;
    return MP4_OK;
}

/* ------------------------------------------------------------------ codec identification */

static const char *codec_name(mp4_codec_t c, const char *fourcc)
{
    switch (c) {
    case MP4_CODEC_MJPEG:   return "Motion-JPEG";
    case MP4_CODEC_MJPEG_B: return "Motion-JPEG B";
    case MP4_CODEC_H264:    return "H.264";
    case MP4_CODEC_H265:    return "H.265";
    case MP4_CODEC_MPEG4:   return "MPEG-4 video";
    case MP4_CODEC_AAC:     return "AAC";
    case MP4_CODEC_MP3:     return "MP3";
    case MP4_CODEC_PCM:     return "PCM";
    case MP4_CODEC_NONE:    return "none";
    default:                return fourcc;   /* the sample entry type is the best name we have */
    }
}

/* Parses an MPEG-4 'esds' payload (after version/flags): ES_Descriptor (tag 3) > DecoderConfigDescriptor
 * (tag 4: objectTypeIndication) > DecoderSpecificInfo (tag 5: e.g. AAC AudioSpecificConfig). Descriptor
 * lengths use 1-4 bytes of 7 bits, high bit = "more bytes follow" (ISO/IEC 14496-1 expandable class). */
static void parse_esds(const uint8_t *p, size_t n, mp4_track_t *tr)
{
    size_t i = 0;
    while (i + 2 <= n) {
        uint8_t tag = p[i++];
        uint32_t len = 0;
        for (int k = 0; k < 4 && i < n; k++) {
            uint8_t c = p[i++];
            len = len << 7 | (c & 0x7F);
            if (!(c & 0x80)) break;
        }
        if (tag == 3) {                         /* ES_Descriptor: id(2) flags(1) [optional fields], then children */
            if (i + 3 > n) return;
            uint8_t fl = p[i + 2];
            i += 3;
            if (fl & 0x80) i += 2;              /* dependsOn_ES_ID */
            if (fl & 0x40) i += 1 + (i < n ? p[i] : 0);   /* URL */
            if (fl & 0x20) i += 2;              /* OCR_ES_Id */
        } else if (tag == 4) {                  /* DecoderConfigDescriptor: OTI(1) streamType(1) buffer/bitrates(11) */
            if (i + 13 > n) return;
            tr->object_type = p[i];
            i += 13;                            /* its DecoderSpecificInfo child follows */
        } else if (tag == 5) {
            size_t m = len < n - i ? len : n - i;
            if (m > MP4_MAX_DSI) m = MP4_MAX_DSI;
            memcpy(tr->dsi, p + i, m);
            tr->dsi_len = (uint8_t)m;
            return;
        } else {
            i += len;
        }
    }
}

/* Looks for 'esds' (directly, or inside a QuickTime 'wave' box as in .mov AAC) and parses it, or for 'pcmC'
 * (ISO 23003-5 PCM: format flags bit 0 = little-endian, then sample size). */
static mp4_err_t parse_entry_children(const mp4_io_t *io, uint64_t pos, uint64_t end, mp4_track_t *tr)
{
    box_t b;
    int r;
    while ((r = next_box(io, &pos, end, &b)) == 1) {
        if (is_type(b.type, "esds")) {
            uint8_t buf[ESDS_MAX];
            uint64_t n = b.end - b.body;
            if (n < 4) continue;
            if (n > sizeof(buf)) n = sizeof(buf);
            if (io->read_at(io->ctx, b.body, buf, n)) return MP4_ERR_IO;
            parse_esds(buf + 4, n - 4, tr);
        } else if (is_type(b.type, "wave")) {
            mp4_err_t e = parse_entry_children(io, b.body, b.end, tr);
            if (e) return e;
        } else if (is_type(b.type, "pcmC")) {
            uint8_t p[6];
            if (read_body(io, &b, 0, p, 6) == 0) {
                tr->big_endian = !(p[4] & 1);
                tr->bits = p[5];
            }
        }
    }
    return r == -1 ? MP4_ERR_IO : MP4_OK;   /* trailing junk inside a sample entry is tolerated */
}

/* Video sample entry (after the 8-byte SampleEntry header + 8 bytes reserved/data_reference_index):
 * pre_defined/reserved(16) width(2) height(2) resolution(8) reserved(4) frame_count(2) compressorname(32)
 * depth(2) pre_defined(2) = 70 bytes, then child boxes ('esds', 'avcC', 'pasp'...). */
static mp4_err_t parse_video_entry(const mp4_io_t *io, const box_t *e, mp4_track_t *tr)
{
    uint8_t v[70];
    if (read_body(io, e, 8, v, sizeof(v))) return MP4_ERR_FORMAT;
    tr->width = be16(v + 16);
    tr->height = be16(v + 18);

    const char *f = tr->fourcc;
    if (!strcmp(f, "jpeg") || !strcmp(f, "mjpa") || !strcmp(f, "dmb1") || !strcmp(f, "AVDJ")) {
        tr->codec = MP4_CODEC_MJPEG;
    } else if (!strcmp(f, "mjpb")) {
        tr->codec = MP4_CODEC_MJPEG_B;
    } else if (!strcmp(f, "avc1") || !strcmp(f, "avc3")) {
        tr->codec = MP4_CODEC_H264;
    } else if (!strcmp(f, "hvc1") || !strcmp(f, "hev1")) {
        tr->codec = MP4_CODEC_H265;
    } else if (!strcmp(f, "mp4v")) {
        /* .mp4 files carry every MPEG-4 Systems video codec as 'mp4v'; the 'esds' object type says which.
         * 0x6C is JPEG (ISO/IEC 10918-1), which is what ffmpeg writes for "-c:v mjpeg" into .mp4. */
        mp4_err_t err = parse_entry_children(io, e->body + 8 + sizeof(v), e->end, tr);
        if (err) return err;
        tr->codec = tr->object_type == 0x6C ? MP4_CODEC_MJPEG : MP4_CODEC_MPEG4;
    } else {
        tr->codec = MP4_CODEC_OTHER_VIDEO;
    }
    return MP4_OK;
}

/* Audio sample entry (after the 8-byte SampleEntry header + 8 bytes reserved/data_reference_index):
 *   version(2) revision(2) vendor(4) channels(2) samplesize(2) compression_id(2) packet_size(2) rate(4, 16.16)
 * QuickTime version 1 appends 16 bytes; version 2 appends 36 with the real rate (float64), channel count,
 * bits and format flags (bit 1 = big-endian), used for 'lpcm' and rates above 65535 Hz. */
static mp4_err_t parse_audio_entry(const mp4_io_t *io, const box_t *e, mp4_track_t *tr)
{
    uint8_t a[56];
    if (read_body(io, e, 8, a, 20)) return MP4_ERR_FORMAT;
    uint32_t ver = be16(a);
    tr->channels = be16(a + 8);
    tr->bits = be16(a + 10);
    tr->sample_rate = be32(a + 16) >> 16;
    uint32_t extra = ver == 1 ? 16 : ver == 2 ? 36 : 0;
    const char *f = tr->fourcc;
    tr->big_endian = !strcmp(f, "twos") || !strcmp(f, "lpcm") || !strcmp(f, "ipcm");
    if (ver == 2) {
        if (read_body(io, e, 8, a, 56)) return MP4_ERR_FORMAT;
        uint64_t raw = be64(a + 24);
        double rate;
        memcpy(&rate, &raw, sizeof(rate));            /* IEEE 754 double, big-endian in the file */
        tr->sample_rate = rate > 0 && rate < 1e6 ? (uint32_t)(rate + 0.5) : 0;
        tr->channels = (uint16_t)be32(a + 32);
        tr->bits = (uint16_t)be32(a + 40);
        tr->big_endian = (be32(a + 44) & 2) != 0;
    }

    if (!strcmp(f, "sowt") || !strcmp(f, "twos") || !strcmp(f, "lpcm") || !strcmp(f, "ipcm") ||
        !strcmp(f, "raw ")) {
        tr->codec = MP4_CODEC_PCM;
    } else if (!strcmp(f, ".mp3")) {
        tr->codec = MP4_CODEC_MP3;
    } else {
        tr->codec = MP4_CODEC_OTHER_AUDIO;   /* 'mp4a' is refined by its object type below */
    }
    mp4_err_t err = parse_entry_children(io, e->body + 8 + 20 + extra, e->end, tr);
    if (err) return err;
    if (!strcmp(f, "mp4a")) {
        uint8_t o = tr->object_type;
        if (o == 0x40 || (o >= 0x66 && o <= 0x68)) tr->codec = MP4_CODEC_AAC;   /* MPEG-4 / MPEG-2 AAC */
        else if (o == 0x69 || o == 0x6B) tr->codec = MP4_CODEC_MP3;            /* MPEG-2 / MPEG-1 audio */
    }
    return MP4_OK;
}

/* 'stsd': version/flags(4) entry_count(4), then sample entries. Only the first one matters: every sample of
 * the files we handle uses description 1. */
static mp4_err_t parse_stsd(const mp4_io_t *io, const box_t *b, uint32_t handler, mp4_track_t *tr)
{
    uint64_t pos = b->body + 8;
    box_t e;
    if (b->end - b->body < 8 || next_box(io, &pos, b->end, &e) != 1) return MP4_ERR_FORMAT;
    for (int i = 0; i < 4; i++) tr->fourcc[i] = (char)(e.type >> (24 - 8 * i));
    tr->fourcc[4] = 0;
    for (int i = 0; i < 4; i++) {
        if ((uint8_t)tr->fourcc[i] < 0x20 || (uint8_t)tr->fourcc[i] > 0x7E) tr->fourcc[i] = '?';
    }
    mp4_err_t err = MP4_OK;
    if (is_type(handler, "vide")) err = parse_video_entry(io, &e, tr);
    else if (is_type(handler, "soun")) err = parse_audio_entry(io, &e, tr);
    tr->codec_name = codec_name(tr->codec, tr->fourcc);
    return err;
}

/* ------------------------------------------------------------------ track / movie */

static mp4_err_t parse_stbl(const mp4_io_t *io, uint64_t pos, uint64_t end, uint32_t handler, mp4_track_t *tr)
{
    box_t b;
    int r;
    mp4_err_t err = MP4_OK;
    while (err == MP4_OK && (r = next_box(io, &pos, end, &b)) == 1) {
        if (is_type(b.type, "stsd")) {
            err = parse_stsd(io, &b, handler, tr);
        } else if (is_type(b.type, "stts")) {
            err = read_table(io, &b, 8, 8, &tr->stts);           /* entries: sample_count(4) delta(4) */
        } else if (is_type(b.type, "stsc")) {
            err = read_table(io, &b, 8, 12, &tr->stsc);          /* first_chunk(4) per_chunk(4) desc(4) */
        } else if (is_type(b.type, "stsz")) {
            uint8_t h[8];
            if (read_body(io, &b, 4, h, 8)) return MP4_ERR_FORMAT;
            tr->sample_size = be32(h);                           /* nonzero: all samples have this size */
            tr->sample_count = be32(h + 4);
            if (tr->sample_size == 0) err = read_table(io, &b, 12, 4, &tr->stsz);
        } else if (is_type(b.type, "stco")) {
            err = read_table(io, &b, 8, 4, &tr->stco);
            tr->co64 = false;
        } else if (is_type(b.type, "co64")) {
            err = read_table(io, &b, 8, 8, &tr->stco);           /* 64-bit offsets: files over 4 GB */
            tr->co64 = true;
        }
    }
    if (err) return err;
    return r == -1 ? MP4_ERR_IO : r == -2 ? MP4_ERR_FORMAT : MP4_OK;
}

/* 'edts' > 'elst': version/flags(4) entry_count(4), then entries of segment_duration (movie timescale),
 * media_time (track timescale; -1 = empty edit, i.e. a delay) and rate(4): 4+4 bytes (v0) or 8+8 (v1).
 * Empty edits before the first real one add up to edit_delay; the first real one gives edit_start. Later
 * edits (cuts, repeats) are ignored: the whole track plays from edit_start on. */
static mp4_err_t parse_edts(const mp4_io_t *io, const box_t *edts, mp4_track_t *tr)
{
    uint64_t pos = edts->body;
    box_t b;
    int r;
    while ((r = next_box(io, &pos, edts->end, &b)) == 1) {
        if (!is_type(b.type, "elst")) continue;
        uint8_t h[8], e[20];
        if (read_body(io, &b, 0, h, 8)) return MP4_ERR_FORMAT;
        uint32_t esize = h[0] == 1 ? 20 : 12, count = be32(h + 4);
        if ((uint64_t)count * esize > b.end - b.body - 8) return MP4_ERR_FORMAT;
        for (uint32_t i = 0; i < count && i < 8; i++) {
            if (read_body(io, &b, 8 + (uint64_t)i * esize, e, esize)) return MP4_ERR_FORMAT;
            uint64_t dur = esize == 20 ? be64(e) : be32(e);
            int64_t media = esize == 20 ? (int64_t)be64(e + 8) : (int32_t)be32(e + 4);
            if (media < 0) {
                tr->edit_delay += dur;
                continue;
            }
            tr->edit_start = media;
            break;
        }
        break;
    }
    return r == -1 ? MP4_ERR_IO : MP4_OK;   /* a damaged edit list only loses the offset */
}

/* Walks a container box's children, calling parse_stbl for 'stbl' and recursing into 'mdia' and 'minf'. The
 * handler ('hdlr') comes before 'minf' in every file seen, but to be safe the 'stbl' range is remembered and
 * parsed once the whole 'mdia' is known. */
static mp4_err_t parse_trak(const mp4_io_t *io, const box_t *trak, mp4_track_t *tr, uint32_t *handler)
{
    uint64_t stbl_pos = 0, stbl_end = 0;
    uint64_t pos[3] = {trak->body}, end[3] = {trak->end};   /* stack: trak, mdia, minf */
    int depth = 0;
    while (depth >= 0) {
        box_t b;
        int r = next_box(io, &pos[depth], end[depth], &b);
        if (r == -1) return MP4_ERR_IO;
        if (r == -2) return MP4_ERR_FORMAT;
        if (r == 0) {
            depth--;
            continue;
        }
        uint8_t h[32];
        if (is_type(b.type, "tkhd")) {
            /* version(1) flags(3), then v0: times(4+4) track_ID(4); v1: times(8+8) track_ID(4) */
            if (read_body(io, &b, 0, h, 24)) return MP4_ERR_FORMAT;
            tr->track_id = be32(h + (h[0] == 1 ? 20 : 12));
        } else if (is_type(b.type, "mdhd")) {
            /* v0: times(4+4) timescale(4) duration(4); v1: times(8+8) timescale(4) duration(8) */
            if (read_body(io, &b, 0, h, 1)) return MP4_ERR_FORMAT;
            if (read_body(io, &b, 0, h, h[0] == 1 ? 32 : 20)) return MP4_ERR_FORMAT;
            if (h[0] == 1) {
                tr->timescale = be32(h + 20);
                tr->duration = be64(h + 24);
            } else {
                tr->timescale = be32(h + 12);
                tr->duration = be32(h + 16);
            }
        } else if (is_type(b.type, "hdlr") && depth == 1) {
            /* version/flags(4) pre_defined(4) handler_type(4). Only the one in 'mdia' counts: QuickTime files
             * have a second, data handler ('alis'/'url ') inside 'minf'. */
            if (read_body(io, &b, 0, h, 12)) return MP4_ERR_FORMAT;
            *handler = be32(h + 8);
        } else if (is_type(b.type, "edts") && depth == 0) {
            mp4_err_t err = parse_edts(io, &b, tr);
            if (err) return err;
        } else if ((is_type(b.type, "mdia") || is_type(b.type, "minf")) && depth < 2) {
            depth++;
            pos[depth] = b.body;
            end[depth] = b.end;
        } else if (is_type(b.type, "stbl")) {
            stbl_pos = b.body;
            stbl_end = b.end;
        }
    }
    if (!stbl_end) return MP4_ERR_FORMAT;
    return parse_stbl(io, stbl_pos, stbl_end, *handler, tr);
}

static mp4_err_t parse_moov(mp4_file_t *f, const box_t *moov, bool *has_mvex)
{
    const mp4_io_t *io = &f->io;
    uint64_t pos = moov->body;
    box_t b;
    int r;
    while ((r = next_box(io, &pos, moov->end, &b)) == 1) {
        if (is_type(b.type, "mvhd")) {
            uint8_t h[24];
            if (read_body(io, &b, 0, h, 24)) return MP4_ERR_FORMAT;
            f->movie_timescale = be32(h + (h[0] == 1 ? 20 : 12));
        } else if (is_type(b.type, "mvex")) {
            *has_mvex = true;                                    /* samples live in 'moof' fragments */
        } else if (is_type(b.type, "trak")) {
            mp4_track_t tr;
            memset(&tr, 0, sizeof(tr));
            uint32_t handler = 0;
            mp4_err_t err = parse_trak(io, &b, &tr, &handler);
            if (err) return err;
            tr.present = true;
            /* The first track of each kind wins; a second video (e.g. a cover picture) or audio track
             * (another language) is ignored. */
            if (is_type(handler, "vide") && !f->video.present) f->video = tr;
            else if (is_type(handler, "soun") && !f->audio.present) f->audio = tr;
        }
    }
    return r == -1 ? MP4_ERR_IO : r == -2 ? MP4_ERR_FORMAT : MP4_OK;
}

mp4_err_t mp4_open(mp4_file_t *f, const mp4_io_t *io)
{
    memset(f, 0, sizeof(*f));
    f->io = *io;

    /* Top level: ftyp, (free), mdat, moov in either order, maybe moof fragments. mdat is never read here, just
     * stepped over by its size, which is how an index at the end of the file is reached. */
    uint64_t pos = 0;
    bool found_moov = false, fragmented = false, first = true;
    box_t b;
    for (;;) {
        int r = next_box(&f->io, &pos, f->io.size, &b);
        if (r == 0) break;
        if (r == -1) return MP4_ERR_IO;
        if (r == -2) {
            /* A box running past the end of the file: a truncated download. Usable if the index was before
             * it; otherwise (or if this is not even an MP4) there is nothing to play. */
            if (found_moov) break;
            return MP4_ERR_FORMAT;
        }
        if (first) {
            /* Sanity check so that random files are not walked: real files start with one of these */
            static const char *const starts[] = {"ftyp", "moov", "mdat", "free", "skip", "wide", "pnot"};
            bool ok = false;
            for (size_t i = 0; i < sizeof(starts) / sizeof(starts[0]); i++) ok |= is_type(b.type, starts[i]);
            if (!ok) return MP4_ERR_FORMAT;
            first = false;
        }
        if (is_type(b.type, "moov") && !found_moov) {
            mp4_err_t err = parse_moov(f, &b, &fragmented);
            if (err) return err;
            found_moov = true;
        } else if (is_type(b.type, "moof")) {
            fragmented = true;
        }
    }
    if (!found_moov) return MP4_ERR_FORMAT;
    if (!f->video.present) return MP4_ERR_NO_VIDEO;
    if (fragmented && f->video.sample_count == 0) return MP4_ERR_FRAGMENTED;
    if (f->video.codec != MP4_CODEC_MJPEG) return MP4_ERR_CODEC;
    if (!f->video.timescale || !f->video.stco.count || !f->video.stsc.count) return MP4_ERR_FORMAT;
    return MP4_OK;
}

const char *mp4_err_str(mp4_err_t e)
{
    switch (e) {
    case MP4_OK:             return "ok";
    case MP4_ERR_IO:         return "read error";
    case MP4_ERR_FORMAT:     return "not a valid MP4/MOV file";
    case MP4_ERR_NO_VIDEO:   return "no video track";
    case MP4_ERR_CODEC:      return "unsupported video codec";
    case MP4_ERR_FRAGMENTED: return "fragmented MP4 is not supported";
    case MP4_ERR_NO_MEM:     return "out of memory";
    }
    return "?";
}

/* ------------------------------------------------------------------ sample iterator */

static void win_setup(mp4_win_t *w, const mp4_table_t *t, uint8_t esize, uint8_t *buf)
{
    w->t = t;
    w->esize = esize;
    w->first = w->n = 0;
    w->buf = buf;
}

/* Returns a pointer to entry idx of the window's table, reloading the window from the file (starting at idx,
 * since tables are walked forwards) when idx is not in it. NULL on a read error or idx out of range. The
 * pointer is only valid until the next call on the same window. */
static const uint8_t *win_get(const mp4_io_t *io, mp4_win_t *w, uint32_t idx)
{
    if (idx >= w->t->count) return NULL;
    if (idx < w->first || idx >= w->first + w->n) {
        uint32_t cap = MP4_WIN_BYTES / w->esize;
        uint32_t n = w->t->count - idx < cap ? w->t->count - idx : cap;
        if (io->read_at(io->ctx, w->t->off + (uint64_t)idx * w->esize, w->buf, (size_t)n * w->esize)) {
            w->n = 0;
            return NULL;
        }
        w->first = idx;
        w->n = n;
    }
    return w->buf + (size_t)(idx - w->first) * w->esize;
}

mp4_err_t mp4_iter_init(mp4_iter_t *it, const mp4_io_t *io, const mp4_track_t *tr)
{
    memset(it, 0, sizeof(*it));
    uint8_t *mem = MP4_ALLOC(4 * MP4_WIN_BYTES);
    if (!mem) return MP4_ERR_NO_MEM;
    it->io = io;
    it->tr = tr;
    win_setup(&it->stts, &tr->stts, 8, mem);
    win_setup(&it->stsc, &tr->stsc, 12, mem + MP4_WIN_BYTES);
    win_setup(&it->stsz, &tr->stsz, 4, mem + 2 * MP4_WIN_BYTES);
    win_setup(&it->stco, &tr->stco, tr->co64 ? 8 : 4, mem + 3 * MP4_WIN_BYTES);
    it->chunk = UINT32_MAX;              /* "before the first chunk": the first sample moves to chunk 0 */
    return MP4_OK;
}

void mp4_iter_free(mp4_iter_t *it)
{
    free(it->stts.buf);                  /* the four windows are one allocation starting here */
    memset(it, 0, sizeof(*it));
}

/* Moves to the next chunk that holds samples, setting pos and left_in_chunk. stsc runs say "from chunk
 * first_chunk (1-based) on, each chunk has samples_per_chunk samples" until the next run's first chunk. */
static int next_chunk(mp4_iter_t *it)
{
    const mp4_track_t *tr = it->tr;
    for (;;) {
        it->chunk++;
        if (it->chunk >= tr->stco.count) return -1;              /* tables disagree: more samples than chunks */
        while (it->stsc_i + 1 < tr->stsc.count) {
            const uint8_t *e = win_get(it->io, &it->stsc, it->stsc_i + 1);
            if (!e) return -1;
            if (be32(e) - 1 > it->chunk) break;                  /* next run has not started yet */
            it->stsc_i++;
        }
        const uint8_t *e = win_get(it->io, &it->stsc, it->stsc_i);
        if (!e) return -1;
        uint32_t per_chunk = be32(e + 4);
        const uint8_t *c = win_get(it->io, &it->stco, it->chunk);
        if (!c) return -1;
        it->pos = tr->co64 ? be64(c) : be32(c);
        it->left_in_chunk = per_chunk;
        if (per_chunk) return 0;                                 /* empty chunks are skipped */
    }
}

int mp4_iter_next(mp4_iter_t *it, mp4_sample_t *s)
{
    const mp4_track_t *tr = it->tr;
    if (it->sample >= tr->sample_count) return 0;
    if (it->left_in_chunk == 0 && next_chunk(it)) return -1;

    uint32_t size = tr->sample_size;
    if (!size) {
        const uint8_t *p = win_get(it->io, &it->stsz, it->sample);
        if (!p) return -1;
        size = be32(p);
    }

    /* stts runs: "sample_count samples, each lasting delta". Past the last run the last delta is kept. */
    while (it->stts_left == 0 && it->stts_i < tr->stts.count) {
        const uint8_t *p = win_get(it->io, &it->stts, it->stts_i++);
        if (!p) return -1;
        it->stts_left = be32(p);
        it->stts_delta = be32(p + 4);
    }
    if (it->stts_left) it->stts_left--;

    /* A sample past the end of the file means the file was cut short (e.g. an interrupted copy): end here */
    if (it->pos > it->io->size || size > it->io->size - it->pos) return 0;

    s->index = it->sample;
    s->offset = it->pos;
    s->size = size;
    s->dts = it->dts;
    s->duration = it->stts_delta;
    it->dts += it->stts_delta;
    it->pos += size;
    it->left_in_chunk--;
    it->sample++;
    return 1;
}

int mp4_iter_next_run(mp4_iter_t *it, mp4_sample_t *s, uint32_t max_bytes)
{
    const mp4_track_t *tr = it->tr;
    uint32_t size = tr->sample_size;
    if (!size) return mp4_iter_next(it, s);
    if (it->sample >= tr->sample_count) return 0;
    if (it->left_in_chunk == 0 && next_chunk(it)) return -1;

    /* As many samples as fit, without leaving the chunk (the next chunk may be elsewhere in the file) */
    uint32_t n = max_bytes / size;
    if (n == 0) n = 1;
    if (n > it->left_in_chunk) n = it->left_in_chunk;
    if (n > tr->sample_count - it->sample) n = tr->sample_count - it->sample;
    if (it->pos > it->io->size) return 0;
    uint64_t avail = (it->io->size - it->pos) / size;   /* cut-off file: end with the last whole sample */
    if (avail < n) n = (uint32_t)avail;
    if (n == 0) return 0;

    /* Sum the durations over the stts runs the samples span */
    uint64_t dur = 0;
    for (uint32_t k = n; k;) {
        while (it->stts_left == 0 && it->stts_i < tr->stts.count) {
            const uint8_t *p = win_get(it->io, &it->stts, it->stts_i++);
            if (!p) return -1;
            it->stts_left = be32(p);
            it->stts_delta = be32(p + 4);
        }
        uint32_t take = it->stts_left == 0 || it->stts_left > k ? k : it->stts_left;
        if (it->stts_left) it->stts_left -= take;
        dur += (uint64_t)take * it->stts_delta;
        k -= take;
    }

    s->index = it->sample;
    s->offset = it->pos;
    s->size = n * size;
    s->dts = it->dts;
    s->duration = (uint32_t)dur;
    it->dts += dur;
    it->pos += (uint64_t)n * size;
    it->left_in_chunk -= n;
    it->sample += n;
    return 1;
}

int64_t mp4_time_us(const mp4_file_t *f, const mp4_track_t *tr, uint64_t dts)
{
    if (!tr->timescale) return 0;
    int64_t t = ((int64_t)dts - tr->edit_start) * 1000000 / (int64_t)tr->timescale;
    if (f->movie_timescale) t += (int64_t)(tr->edit_delay * 1000000 / f->movie_timescale);
    return t;
}
