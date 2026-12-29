/* Stand-in for miniz.h (not part of miniz; written for this project, see README.md in this folder).
 *
 * Only miniz's inflater is vendored here (miniz_tinfl.c/.h, miniz_common.h from miniz 3.0.2), for the
 * streaming PNG decoder (src/image/png_stream.c). miniz_tinfl.c includes "miniz.h"; this file gives it just
 * the inflate part. Quoted includes look in this folder first, so this is the file it gets, never the ROM
 * copy of an older miniz.h that ESP-IDF's esp_rom component puts on the include path.
 *
 * The public tinfl functions are renamed with a png_ prefix: the ESP32-S31 ROM also exports tinfl_decompress
 * & co. (miniz 1.x, older inflater with a different state layout, linked by symbol assignment in
 * esp32s31.rom.ld), and the names must not collide. No allocator is compiled in (MINIZ_NO_MALLOC): the caller
 * owns the decompressor state and the 32 KB window, in PSRAM.
 *
 * MINIZ_USE_UNALIGNED_LOADS_AND_STORES, MINIZ_LITTLE_ENDIAN and MINIZ_HAS_64BIT_REGISTERS are left undefined
 * (0): byte-wise loads and a 32-bit bit buffer, the same code on the device and in the host tests. */
#pragma once

#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#define MINIZ_NO_MALLOC

#define tinfl_decompress                 png_tinfl_decompress
#define tinfl_decompress_mem_to_heap     png_tinfl_decompress_mem_to_heap
#define tinfl_decompress_mem_to_mem      png_tinfl_decompress_mem_to_mem
#define tinfl_decompress_mem_to_callback png_tinfl_decompress_mem_to_callback

#include "miniz_common.h"
#include "miniz_tinfl.h"
