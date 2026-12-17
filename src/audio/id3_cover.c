#include <stdbool.h>
#include <string.h>
#include "id3_cover.h"

static size_t read_size(const uint8_t *p, unsigned bytes, bool syncsafe)
{
    unsigned shift = syncsafe ? 7 : 8;
    size_t n = 0;
    for (unsigned i = 0; i < bytes; i++) {
        if (syncsafe && (p[i] & 0x80)) return SIZE_MAX;
        n = (n << shift) | p[i];
    }
    return n;
}

id3_tag_t id3_read_header(const uint8_t header[10])
{
    if (memcmp(header, "ID3", 3) || header[3] < 2 || header[3] > 4) return (id3_tag_t){0};
    size_t size = read_size(header + 6, 4, true);
    if (size == SIZE_MAX) return (id3_tag_t){0};
    return (id3_tag_t){.size = size, .version = header[3], .flags = header[5]};
}

static size_t deunsync(uint8_t *p, size_t n)
{
    size_t out = 0;
    for (size_t i = 0; i < n; i++) {
        p[out++] = p[i];
        if (p[i] == 0xff && i + 1 < n && p[i + 1] == 0) i++;
    }
    return out;
}

static id3_picture_t picture_frame(uint8_t *p, size_t size, bool legacy, unsigned *type)
{
    if (size < 6 || p[0] > 3) return (id3_picture_t){0};
    unsigned encoding = *p++;
    uint8_t *end = p + size - 1;
    if (legacy) {
        p += 3;
    } else {
        p = memchr(p, 0, end - p);
        if (!p) return (id3_picture_t){0};
        p++;
    }
    if (p >= end) return (id3_picture_t){0};
    *type = *p++;

    size_t unit = encoding == 1 || encoding == 2 ? 2 : 1;
    while ((size_t)(end - p) >= unit) {
        bool terminator = !p[0] && (unit == 1 || !p[1]);
        p += unit;
        if (terminator) {
            size = end - p;
            if ((size >= 3 && !memcmp(p, "\xff\xd8\xff", 3)) ||
                (size >= 8 && !memcmp(p, "\x89PNG\r\n\x1a\n", 8)))
                return (id3_picture_t){.data = p, .size = size};
            break;
        }
    }
    return (id3_picture_t){0};
}

id3_picture_t id3_find_picture(uint8_t *tag, id3_tag_t info)
{
    id3_picture_t first = {0};
    bool legacy = info.version == 2;
    bool v24 = info.version == 4;
    bool unsync = info.flags & 0x80;
    size_t remaining = info.size;
    if (legacy && (info.flags & 0x40)) return first;   /* compressed v2.2 tag */
    if (unsync && !v24) remaining = deunsync(tag, remaining);

    if (!legacy && (info.flags & 0x40)) {
        if (remaining < 4) return first;
        size_t extended = read_size(tag, 4, v24);
        if (extended > remaining || (!v24 && extended > remaining - 4)) return first;
        extended += v24 ? 0 : 4;
        if (extended < 4) return first;
        tag += extended;
        remaining -= extended;
    }

    const size_t header_size = legacy ? 6 : 10;
    while (remaining >= header_size && tag[0]) {
        size_t size = read_size(tag + (legacy ? 3 : 4), legacy ? 3 : 4, v24);
        if (!size || size > remaining - header_size) break;
        uint8_t flags = legacy ? 0 : tag[9];
        if (!memcmp(tag, legacy ? "PIC" : "APIC", legacy ? 3 : 4) &&
            !(flags & (v24 ? 0x0c : 0xc0))) {  /* compressed or encrypted frame */
            uint8_t *body = tag + header_size;
            size_t len = size;
            if (v24 && (unsync || (flags & 0x02))) len = deunsync(body, len);
            unsigned extra = v24 ? ((flags & 0x40) ? 1 : 0) + ((flags & 0x01) ? 4 : 0) : !!(flags & 0x20);
            if (len > extra) {
                unsigned type = 0;
                id3_picture_t pic = picture_frame(body + extra, len - extra, legacy, &type);
                if (pic.data && type == 3) return pic;   /* front cover */
                if (pic.data && !first.data) first = pic;
            }
        }
        tag += header_size + size;
        remaining -= header_size + size;
    }
    return first;
}
