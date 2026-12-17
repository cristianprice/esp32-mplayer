#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct {
    size_t size;
    unsigned version;
    uint8_t flags;
} id3_tag_t;

typedef struct {
    uint8_t *data;
    size_t size;
} id3_picture_t;

id3_tag_t id3_read_header(const uint8_t header[10]);
id3_picture_t id3_find_picture(uint8_t *tag, id3_tag_t info);
