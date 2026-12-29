/* AVI header parser and chunk iterator. See avi.h.
 *
 * RIFF layout (Microsoft AVI file format reference):
 *   chunk = id(4) size(4, little-endian) data, padded to an even size
 *   list  = 'LIST' size(4) type(4) chunks...
 *   RIFF 'AVI ' > LIST 'hdrl' > avih
 *                             > LIST 'strl' > strh, strf, (strd, strn, indx...)   one per stream, in order
 *               > LIST 'INFO', JUNK ...
 *               > LIST 'movi' > ##dc / ##wb chunks, LIST 'rec ' groups, ix## index chunks
 *               > idx1
 *   RIFF 'AVIX' > LIST 'movi' > ...       OpenDML (AVI 2.0) continuation, one per further ~1 GB
 *   RIFF 'AVIX' > ...
 * Everything read from the file is untrusted: sizes are checked against the enclosing list and the file.
 */
#include <string.h>
#include "avi.h"

static uint32_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static bool is_id(const uint8_t *p, const char *s) { return memcmp(p, s, 4) == 0; }

/* Reads n bytes of chunk header at pos into h; fails when they do not fit before end */
static int header_at(const avi_io_t *io, uint64_t pos, uint64_t end, uint8_t *h, int n)
{
    if (pos + n > end) return -1;
    return io->read_at(io->ctx, pos, h, n);
}

/* strh: fccType(4) fccHandler(4) flags(4) priority(2) language(2) initial_frames(4) scale(4) rate(4)
 * start(4) length(4) buffer_size(4) quality(4) sample_size(4) frame(8) */
static void parse_strh(const uint8_t *s, avi_stream_t *st)
{
    st->scale = le32(s + 20);
    st->rate = le32(s + 24);
    st->start = le32(s + 28);
    st->sample_size = le32(s + 44);
}

/* One 'strl' list: [pos, end) holds its chunks. Fills the first video and the first audio stream found. */
static avi_err_t parse_strl(avi_info_t *info, const avi_io_t *io, uint64_t pos, uint64_t end, int stream)
{
    uint8_t h[8], s[48] = {0}, f[40];
    bool have_strh = false;
    char type = 0;   /* 'v' or 'a' once strh was read */
    while (pos + 8 <= end) {
        if (header_at(io, pos, end, h, 8)) return AVI_ERR_IO;
        uint32_t size = le32(h + 4);
        uint64_t data = pos + 8;
        if (size > end - data) return AVI_ERR_FORMAT;
        if (is_id(h, "strh") && size >= 48) {
            if (io->read_at(io->ctx, data, s, 48)) return AVI_ERR_IO;
            have_strh = true;
            type = is_id(s, "vids") ? 'v' : is_id(s, "auds") ? 'a' : 0;
        } else if (is_id(h, "strf") && have_strh) {
            if (type == 'v' && !info->video.present && size >= 20) {
                if (io->read_at(io->ctx, data, f, 20)) return AVI_ERR_IO;
                parse_strh(s, &info->video);
                info->video.present = true;
                info->video.stream = stream;
                /* BITMAPINFOHEADER.biCompression, else the stream header's handler */
                const uint8_t *cc = le32(f + 16) ? f + 16 : s + 4;
                for (int i = 0; i < 4; i++) info->video_fourcc[i] = (cc[i] >= 0x20 && cc[i] < 0x7F) ? cc[i] : '?';
                info->video_fourcc[4] = 0;
            } else if (type == 'a' && !info->audio.present && size >= 14) {
                /* WAVEFORMATEX: tag(2) channels(2) rate(4) avg_bytes(4) block_align(2) bits(2) cb_size(2) extra */
                uint32_t n = size < sizeof(f) ? size : sizeof(f);
                memset(f, 0, sizeof(f));
                if (io->read_at(io->ctx, data, f, n)) return AVI_ERR_IO;
                parse_strh(s, &info->audio);
                info->audio.present = true;
                info->audio.stream = stream;
                info->format_tag = le16(f);
                info->channels = le16(f + 2);
                info->sample_rate = le32(f + 4);
                info->avg_bytes = le32(f + 8);
                info->block_align = le16(f + 12);
                info->bits = size >= 16 ? le16(f + 14) : 8;
                uint32_t cb = size >= 18 ? le16(f + 16) : 0;
                if (cb > size - 18) cb = size >= 18 ? size - 18 : 0;
                if (info->format_tag == 0xFFFE && cb >= 22) {
                    /* WAVE_FORMAT_EXTENSIBLE: valid bits(2) channel mask(4) SubFormat GUID(16), whose first
                     * two bytes are the real format tag */
                    info->format_tag = le16(f + 18 + 6);
                } else if (cb) {
                    uint32_t m = cb < AVI_MAX_EXTRA ? cb : AVI_MAX_EXTRA;
                    if (io->read_at(io->ctx, data + 18, info->extra, m)) return AVI_ERR_IO;
                    info->extra_len = (uint8_t)m;
                }
            }
        }
        pos = data + size + (size & 1);
    }
    return AVI_OK;
}

avi_err_t avi_parse(avi_info_t *info, const avi_io_t *io)
{
    memset(info, 0, sizeof(*info));
    uint8_t h[12];
    if (io->size < 12 || io->read_at(io->ctx, 0, h, 12)) return AVI_ERR_IO;
    if (!is_id(h, "RIFF") || !is_id(h + 8, "AVI ")) return AVI_ERR_FORMAT;
    uint32_t riff_size = le32(h + 4);
    uint64_t end = (uint64_t)riff_size + 8;
    if (end > io->size) end = io->size;   /* truncated file: play what is there */
    /* A RIFF list is padded to an even size like any chunk; an OpenDML 'AVIX' list would follow it */
    info->riff_end = end + (riff_size & 1) <= io->size ? end + (riff_size & 1) : io->size;

    uint64_t pos = 12;
    while (pos + 8 <= end) {
        if (header_at(io, pos, end, h, 12 <= end - pos ? 12 : 8)) return AVI_ERR_IO;
        uint32_t size = le32(h + 4);
        uint64_t data = pos + 8;
        if (is_id(h, "LIST") && size >= 4 && end - pos >= 12) {
            uint64_t list_end = data + size;
            if (is_id(h + 8, "movi")) {
                info->movi_start = data + 4;
                info->movi_end = list_end < end ? list_end : end;   /* a cut-off file still plays its start */
                return AVI_OK;
            }
            if (list_end > end) return AVI_ERR_FORMAT;
            if (is_id(h + 8, "hdrl")) {
                /* avih first: its first field (dwMicroSecPerFrame) is the frame period. Then the stream lists,
                 * numbered in order of appearance. */
                uint64_t p = data + 4;
                int stream = 0;
                while (p + 8 <= list_end) {
                    uint8_t c[12];
                    if (header_at(io, p, list_end, c, 12 <= list_end - p ? 12 : 8)) return AVI_ERR_IO;
                    uint32_t csize = le32(c + 4);
                    if (csize > list_end - p - 8) return AVI_ERR_FORMAT;
                    if (is_id(c, "avih") && csize >= 4) {
                        info->frame_us = le32(c + 8);
                    } else if (is_id(c, "LIST") && csize >= 4 && is_id(c + 8, "strl")) {
                        avi_err_t e = parse_strl(info, io, p + 12, p + 8 + csize, stream++);
                        if (e) return e;
                    }
                    p += 8 + csize + (csize & 1);
                }
            }
            pos = list_end + (size & 1);
            continue;
        }
        if (size > end - data) return AVI_ERR_FORMAT;
        pos = data + size + (size & 1);
    }
    return AVI_ERR_FORMAT;   /* no 'movi' */
}

int avi_next_segment(const avi_io_t *io, uint64_t pos, avi_segment_t *seg)
{
    uint8_t h[12];
    /* Each pass moves pos forward by at least one RIFF header (8 bytes), so this ends */
    while (pos + 12 <= io->size) {
        if (io->read_at(io->ctx, pos, h, 12)) return -1;
        if (!is_id(h, "RIFF") || !is_id(h + 8, "AVIX")) return 0;   /* trailing junk, or another kind of RIFF */
        uint32_t riff_size = le32(h + 4);
        uint64_t end = pos + 8 + riff_size + (riff_size & 1);
        if (end > io->size) end = io->size;   /* the last segment of a cut-off file */
        uint64_t p = pos + 12;
        while (p + 12 <= end) {
            if (io->read_at(io->ctx, p, h, 12)) return -1;
            uint32_t size = le32(h + 4);
            if (is_id(h, "LIST") && size >= 4 && is_id(h + 8, "movi")) {
                seg->movi_start = p + 12;
                seg->movi_end = p + 8 + size < end ? p + 8 + size : end;
                seg->riff_end = end;
                return 1;
            }
            p += 8 + (uint64_t)size + (size & 1);   /* JUNK or other chunks before 'movi' */
        }
        pos = end;   /* an 'AVIX' list without 'movi': try the next one */
    }
    return 0;
}

void avi_iter_init(avi_iter_t *it, const avi_info_t *info, const avi_io_t *io, int stream, const char *type)
{
    it->io = io;
    it->pos = info->movi_start;
    it->end = info->movi_end;
    it->riff_end = info->riff_end;
    it->id[0] = (char)('0' + stream / 10 % 10);
    it->id[1] = (char)('0' + stream % 10);
    it->type[0] = type[0];
    it->type[1] = type[1];
}

int avi_iter_next(avi_iter_t *it, avi_chunk_t *c)
{
    uint8_t h[8];
    for (;;) {
        while (it->pos + 8 <= it->end) {
            if (it->io->read_at(it->io->ctx, it->pos, h, 8)) return -1;
            uint32_t size = le32(h + 4);
            uint64_t data = it->pos + 8;
            if (is_id(h, "LIST")) {           /* 'rec ' groups: step inside by skipping just the list type */
                it->pos = data + 4;
                continue;
            }
            it->pos = data + size + (size & 1);
            bool type_ok = (h[2] == it->type[0] && h[3] == it->type[1]) ||
                           (it->type[0] == 'd' && h[2] == 'd' && h[3] == 'b');   /* uncompressed video frames */
            if (h[0] == it->id[0] && h[1] == it->id[1] && type_ok) {
                if (size > it->end - data) return 0;   /* cut off by the end of the file */
                c->offset = data;
                c->size = size;
                return 1;
            }
        }
        /* End of this 'movi': an OpenDML file goes on in the next RIFF 'AVIX' list */
        avi_segment_t seg;
        int r = avi_next_segment(it->io, it->riff_end, &seg);
        if (r <= 0) return r;
        it->pos = seg.movi_start;
        it->end = seg.movi_end;
        it->riff_end = seg.riff_end;
    }
}

int64_t avi_audio_time_us(const avi_info_t *info, uint64_t chunks_before, uint64_t bytes_before)
{
    const avi_stream_t *a = &info->audio;
    uint64_t samples;
    uint64_t scale = a->scale, rate = a->rate;
    if (!scale || !rate) {
        /* Broken header: fall back to the byte rate, or give up on timing */
        return info->avg_bytes ? (int64_t)(bytes_before * 1000000 / info->avg_bytes) : 0;
    }
    samples = a->start + (a->sample_size ? bytes_before / a->sample_size : chunks_before);
    return (int64_t)(samples * scale * 1000000 / rate);
}
