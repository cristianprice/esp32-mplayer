/* A/V sync helpers: audio clock, AAC AudioSpecificConfig, PCM normalisation. See avsync.h. */
#include <string.h>
#include "avsync.h"

/* ------------------------------------------------------------------ audio clock */

void avclock_init(avclock_t *c, uint32_t rate, int64_t start_us)
{
    memset(c, 0, sizeof(*c));
    c->rate = rate ? rate : 1;
    c->start_us = start_us;
}

/* Position (us from the first frame) of everything written: the upper bound of what can have been heard */
static int64_t written_us(const avclock_t *c)
{
    return (int64_t)(c->written * 1000000 / c->rate);
}

/* Unclamped-from-below estimate at `now`: anchor plus elapsed time, at most what was written */
static int64_t estimate(const avclock_t *c, int64_t now)
{
    int64_t pos = c->anchor_pos;
    if (!c->paused && now > c->anchor_t) pos += now - c->anchor_t;
    int64_t limit = written_us(c);
    return pos < limit ? pos : limit;
}

void avclock_written(avclock_t *c, uint32_t frames, uint32_t delay_us, int64_t now)
{
    c->written += frames;
    if (c->paused) return;   /* a write while paused (should not happen) must not restart the clock */
    int64_t pos = written_us(c) - delay_us;
    if (pos < 0) pos = 0;    /* start-up: less written than the queue holds */
    c->anchor_pos = pos;
    c->anchor_t = now;
    c->started = true;
}

int64_t avclock_now(avclock_t *c, int64_t now)
{
    if (!c->started) return c->start_us;
    int64_t pos = estimate(c, now);
    if (pos < c->last) pos = c->last;
    c->last = pos;
    return c->start_us + pos;
}

void avclock_pause(avclock_t *c, bool pause, int64_t now)
{
    if (pause == c->paused) return;
    if (pause) {
        int64_t pos = estimate(c, now);
        c->anchor_pos = pos > c->last ? pos : c->last;   /* freeze where the picture already is */
        c->anchor_t = now;
        c->paused = true;
    } else {
        c->anchor_t = now;
        c->paused = false;
    }
}

/* ------------------------------------------------------------------ AAC AudioSpecificConfig */

typedef struct {
    const uint8_t *p;
    size_t len, bit;   /* bit position */
} bits_t;

/* Reads n (<= 24) bits, most significant first; sets *ok false when past the end */
static uint32_t get_bits(bits_t *b, int n, bool *ok)
{
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        if (b->bit >= b->len * 8) {
            *ok = false;
            return 0;
        }
        v = v << 1 | ((b->p[b->bit >> 3] >> (7 - (b->bit & 7))) & 1);
        b->bit++;
    }
    return v;
}

static const uint32_t aac_rates[13] = {96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                       22050, 16000, 12000, 11025, 8000,  7350};

/* samplingFrequencyIndex (4 bits), or 0xF followed by the rate in 24 bits. *index is the table index, or
 * 15 when the rate is not one of the indexed rates. */
static uint32_t get_rate(bits_t *b, bool *ok, uint8_t *index)
{
    uint32_t i = get_bits(b, 4, ok);
    uint32_t rate = i == 15 ? get_bits(b, 24, ok) : i < 13 ? aac_rates[i] : 0;
    *index = 15;
    for (uint8_t k = 0; k < 13; k++) {
        if (aac_rates[k] == rate) *index = k;   /* an escaped rate that has an index after all */
    }
    return rate;
}

/* audioObjectType: 5 bits, 31 = escape to 32 + 6 more bits */
static uint32_t get_object_type(bits_t *b, bool *ok)
{
    uint32_t t = get_bits(b, 5, ok);
    return t == 31 ? 32 + get_bits(b, 6, ok) : t;
}

bool aac_asc_parse(const uint8_t *p, size_t len, aac_asc_t *out)
{
    bits_t b = {p, len, 0};
    bool ok = true;
    memset(out, 0, sizeof(*out));
    uint8_t index, ext_index;
    uint32_t type = get_object_type(&b, &ok);
    uint32_t rate = get_rate(&b, &ok, &index);
    uint32_t chan = get_bits(&b, 4, &ok);
    uint32_t ext_rate = 0;
    if (type == 5 || type == 29) {
        /* Explicit SBR (and PS): the extension rate, then the underlying core object type */
        out->sbr = true;
        ext_rate = get_rate(&b, &ok, &ext_index);
        type = get_object_type(&b, &ok);
    }
    /* Main, LC, SSR, LTP: what the decoder handles */
    if (!ok || type < 1 || type > 4 || !rate || index > 12) return false;
    out->object_type = (uint8_t)type;
    out->sf_index = index;
    out->sample_rate = rate;
    out->out_rate = ext_rate ? ext_rate : rate;
    out->chan_config = (uint8_t)chan;
    out->channels = chan == 7 ? 8 : chan < 7 ? (uint8_t)chan : 0;
    return true;
}

bool aac_adts_header(const aac_asc_t *asc, size_t payload_len, uint8_t out[AAC_ADTS_HEADER])
{
    size_t len = payload_len + AAC_ADTS_HEADER;   /* frame_length counts the header too */
    if (len > 0x1FFF || !asc->chan_config || asc->chan_config > 7) return false;
    unsigned profile = asc->object_type - 1u;      /* ADTS profile = object type - 1 */
    out[0] = 0xFF;                                 /* syncword 0xFFF ... */
    out[1] = 0xF1;                                 /* ... MPEG-4, layer 0, no CRC */
    out[2] = (uint8_t)(profile << 6 | asc->sf_index << 2 | asc->chan_config >> 2);
    out[3] = (uint8_t)((asc->chan_config & 3) << 6 | len >> 11);
    out[4] = (uint8_t)(len >> 3);
    out[5] = (uint8_t)((len & 7) << 5 | 0x1F);     /* buffer fullness 0x7FF = variable bitrate */
    out[6] = 0xFC;                                 /* ... and one raw data block */
    return true;
}

/* ------------------------------------------------------------------ PCM normalisation */

void pcm_normalize(uint8_t *p, size_t bytes, unsigned bits, bool big_endian, bool signed8)
{
    if (bits == 8) {
        if (signed8) {
            for (size_t i = 0; i < bytes; i++) p[i] ^= 0x80;   /* -128..127 -> 0..255 */
        }
        return;
    }
    if (!big_endian) return;
    size_t w = bits / 8;
    if (w < 2) return;
    for (size_t i = 0; i + w <= bytes; i += w) {
        for (size_t a = i, z = i + w - 1; a < z; a++, z--) {
            uint8_t t = p[a];
            p[a] = p[z];
            p[z] = t;
        }
    }
}
