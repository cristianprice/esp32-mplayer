#include <assert.h>
#include <string.h>
#include "id3_cover.h"

static void prefers_front_cover(void)
{
    uint8_t frames[] =
        "APIC\0\0\0\x11\0\0" "\0image/jpeg\0\x04\0\xff\xd8\xff"
        "APIC\0\0\0\x15\0\0" "\0image/png\0\x03\0\x89PNG\r\n\x1a\n";
    id3_picture_t art = id3_find_picture(frames, (id3_tag_t){.size = sizeof(frames) - 1, .version = 3});
    assert(art.size == 8);
    assert(!memcmp(art.data, "\x89PNG\r\n\x1a\n", 8));
}

static void handles_unsynced_utf16_picture(void)
{
    uint8_t frame[] = "APIC\0\0\0\x18\0\x02" "\1image/jpeg\0\x03\xff\xfe" "x\0\0\0"
                      "\xff\xd8\xff\0\xe0";
    id3_picture_t art = id3_find_picture(frame, (id3_tag_t){.size = sizeof(frame) - 1, .version = 4});
    assert(art.size == 4);
    assert(!memcmp(art.data, "\xff\xd8\xff\xe0", 4));
}

static void ignores_truncated_frames(void)
{
    uint8_t frame[] = "APIC\0\0\0\x20\0\0" "\0image/jpeg\0\x03\0\xff\xd8\xff";
    assert(!id3_find_picture(frame, (id3_tag_t){.size = sizeof(frame) - 1, .version = 3}).data);
}

int main(void)
{
    const uint8_t header[10] = "ID3\x04\0\0\0\0\1\0";
    id3_tag_t tag = id3_read_header(header);
    assert(tag.version == 4 && tag.size == 128);
    prefers_front_cover();
    handles_unsynced_utf16_picture();
    ignores_truncated_frames();
}
