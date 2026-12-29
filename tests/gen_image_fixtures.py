#!/usr/bin/env python3
"""Writes tests/image_fixtures.h: tiny PNG and BMP files for tests/image_decode_test.c.

The files are built by hand here (only zlib is needed) so that every PNG variant the decoder must handle can
be produced, including Adam7 interlacing, which common image libraries do not write.
Run: python3 tests/gen_image_fixtures.py > tests/image_fixtures.h
"""
import struct
import zlib

# Adam7 passes: x start, y start, x step, y step
ADAM7 = [(0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2)]


def chunk(kind, data):
    body = kind + data
    return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xffffffff)


def pack_row(samples, depth):
    """Packs one row of integer samples at the given bit depth (filter byte not included)."""
    if depth == 8:
        return bytes(samples)
    if depth == 16:
        return b"".join(struct.pack(">H", s) for s in samples)
    out, acc, bits = bytearray(), 0, 0
    for s in samples:
        acc = acc << depth | s
        bits += depth
        if bits == 8:
            out.append(acc)
            acc, bits = 0, 0
    if bits:
        out.append(acc << (8 - bits))
    return bytes(out)


def png(width, height, ctype, depth, pixels, palette=None, trns=None, interlace=False, filt=0):
    """pixels: list of rows, each a list of per-pixel sample tuples. filt: filter type used on every row
    (only 0 = none and 1 = sub are produced; sub exercises the unfilter step)."""
    def scanlines(rows):
        raw = bytearray()
        for row in rows:
            line = pack_row([s for px in row for s in px], depth)
            if filt == 1:
                bpp = max(1, len(row[0]) * depth // 8)
                line = bytes((line[i] - (line[i - bpp] if i >= bpp else 0)) & 0xff for i in range(len(line)))
            raw += bytes([filt]) + line
        return raw

    if interlace:
        raw = bytearray()
        for x0, y0, dx, dy in ADAM7:
            sub = [[pixels[y][x] for x in range(x0, width, dx)] for y in range(y0, height, dy)]
            if sub and sub[0]:
                raw += scanlines(sub)
    else:
        raw = scanlines(pixels)
    out = b"\x89PNG\r\n\x1a\n"
    out += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, depth, ctype, 0, 0, 1 if interlace else 0))
    if palette:
        out += chunk(b"PLTE", b"".join(bytes(c) for c in palette))
    if trns is not None:
        out += chunk(b"tRNS", trns)
    out += chunk(b"IDAT", zlib.compress(bytes(raw), 9))
    out += chunk(b"IEND", b"")
    return out


def bmp(width, height, bpp, rows, palette=None, top_down=False, masks=None):
    """rows: top row first, each a list of raw pixel values (palette index or packed integer)."""
    stride = (width * bpp + 31) // 32 * 4
    data = bytearray()
    for row in (rows if top_down else rows[::-1]):
        if bpp == 24:
            line = b"".join(struct.pack("<I", v)[:3] for v in row)
        elif bpp == 32:
            line = b"".join(struct.pack("<I", v) for v in row)
        elif bpp == 16:
            line = b"".join(struct.pack("<H", v) for v in row)
        else:
            line = pack_row(row, bpp)
        data += line + bytes(stride - len(line))
    pal = b"".join(bytes([b, g, r, 0]) for r, g, b in (palette or []))
    extra = struct.pack("<III", *masks) if masks else b""
    off = 14 + 40 + len(extra) + len(pal)
    info = struct.pack("<IiiHHIIiiII", 40, width, -height if top_down else height, 1, bpp, 3 if masks else 0,
                       len(data), 2835, 2835, len(palette or []), 0)
    return b"BM" + struct.pack("<IHHI", off + len(data), 0, 0, off) + info + extra + pal + bytes(data)


R, G, B, W, K = (255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 255), (0, 0, 0)

# Pattern for the interlaced and filtered tests: every pixel a different colour
def pattern(w, h):
    return [[((x * 37) & 0xff, (y * 53) & 0xff, (x * y * 11) & 0xff) for x in range(w)] for y in range(h)]


fixtures = {
    # 4x1 RGBA: opaque red, half-transparent green, fully transparent blue, opaque white
    "png_rgba": png(4, 1, 6, 8, [[R + (255,), G + (128,), B + (0,), W + (255,)]]),
    # 4x1 palette with tRNS: index 0 transparent red, 1 opaque yellow, 2 white at alpha 64, 3 (no tRNS) blue
    "png_palette": png(4, 1, 3, 8, [[(0,), (1,), (2,), (3,)]], palette=[R, (255, 255, 0), W, B],
                       trns=bytes([0, 255, 64])),
    # 4x1 2-bit palette (packed samples)
    "png_palette2": png(4, 1, 3, 2, [[(3,), (2,), (1,), (0,)]], palette=[K, R, G, B]),
    # 13x11 Adam7-interlaced RGB pattern (all seven passes non-empty)
    "png_interlaced": png(13, 11, 2, 8, pattern(13, 11), interlace=True),
    # 13x11 RGB pattern with the "sub" filter on each row
    "png_sub_filter": png(13, 11, 2, 8, pattern(13, 11), filt=1),
    # 3x1 8-bit grey 0, 128, 255
    "png_grey8": png(3, 1, 0, 8, [[(0,), (128,), (255,)]]),
    # 3x1 8-bit grey, colour key on 0x34 (that pixel becomes transparent -> black)
    "png_grey_key": png(3, 1, 0, 8, [[(255,), (0x34,), (128,)]], trns=struct.pack(">H", 0x34)),
    # 2-bit grey: 0, 1, 2, 3 -> 0, 85, 170, 255
    "png_grey2": png(4, 1, 0, 2, [[(0,), (1,), (2,), (3,)]]),
    # 3x1 16-bit grey: decoded by png_stream.c (high byte of each sample)
    "png_grey16": png(3, 1, 0, 16, [[(0xffff,), (0x1234,), (0x8000,)]]),
    # 2x1 grey + alpha: white at alpha 255 and white at alpha 0
    "png_grey_alpha": png(2, 1, 4, 8, [[(255, 255), (255, 0)]]),
    # 2x1 16-bit RGB: decoded by png_stream.c
    "png_rgb16": png(2, 1, 2, 16, [[(65535, 0, 0), (0, 65535, 0)]]),
    # the same, interlaced: goes to LVGL's lodepng, which has no 16-bit support, so it is refused
    "png_rgb16_interlaced": png(2, 1, 2, 16, [[(65535, 0, 0), (0, 65535, 0)]], interlace=True),
    # 4x4 in 2x2 blocks red/green/blue/white: downscaled to 2x2 each pixel is one block
    "png_blocks": png(4, 4, 2, 8, [[R, R, G, G], [R, R, G, G], [B, B, W, W], [B, B, W, W]]),
    # 2x1 black + white: downscaled to 1x1 averages to mid grey
    "png_avg": png(2, 1, 2, 8, [[K, W]]),
    # 8x4 solid red: fitted into 4x4 gives 4x2
    "png_wide": png(8, 4, 2, 8, [[R] * 8 for _ in range(4)]),
    # 3x2 24-bit bottom-up BMP (rows padded to 12 bytes): top row R G B, bottom row W K R
    "bmp24": bmp(3, 2, 24, [[0xff0000, 0x00ff00, 0x0000ff], [0xffffff, 0x000000, 0xff0000]]),
    # 3x1 8-bit palette BMP
    "bmp8": bmp(3, 1, 8, [[2, 0, 1]], palette=[R, G, B]),
    # 9x2 1-bit top-down BMP: row 0 alternates, row 1 all set
    "bmp1_top": bmp(9, 2, 1, [[1, 0] * 4 + [1], [1] * 9], palette=[K, W], top_down=True),
    # 2x1 32-bit BMP with bit masks in R,G,B,A byte order (0xAABBGGRR): red, blue
    "bmp32_masks": bmp(2, 1, 32, [[0xff0000ff, 0xffff0000]], masks=(0x000000ff, 0x0000ff00, 0x00ff0000)),
    # 2x1 16-bit default 555 BMP: red, green
    "bmp16": bmp(2, 1, 16, [[0x7c00, 0x03e0]]),
}

# Header-only PNGs for the size checks: 20000 px wide (over the per-side cap) and 4000x4000 (over lodepng's
# pixel cap when interlaced; streamed when not, where the missing image data makes it a damaged file)
def header_only(w, h, interlace=0):
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, interlace)) + \
        chunk(b"IEND", b"")


fixtures["png_too_wide"] = header_only(20000, 10)
fixtures["png_too_many"] = header_only(4000, 4000)
fixtures["png_too_many_interlaced"] = header_only(4000, 4000, 1)
fixtures["png_truncated"] = fixtures["png_blocks"][:-30]

print("/* Generated by tests/gen_image_fixtures.py: do not edit. */")
print("#include <stdint.h>")
for name, data in fixtures.items():
    body = ",".join(str(b) for b in data)
    print(f"static const uint8_t {name}[{len(data)}] = {{{body}}};")
