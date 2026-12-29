#!/usr/bin/env python3
"""Writes the PNG files for tests/png_stream_test.c into a folder, with a reference for each.

Usage: python3 tests/gen_png_cases.py OUTDIR     (tests/png_stream_test.sh runs it)

Every PNG variant png_stream.c must handle is built by hand (only zlib needed): all colour type / bit depth
pairs, tRNS alpha and colour keys, all five row filters (cycled per row, so every filter meets every other),
the zlib stream split over IDAT chunks of awkward sizes (1 byte, empty, ...), stored and fixed-Huffman zlib
blocks, ancillary chunks to skip, and a picture big enough for the 32 KB inflate window to wrap many times.
Plus damaged files that must be refused.

For each good file NAME.png the expected picture is NAME.rgb: width * height * 3 bytes of R,G,B, computed
here from the samples the way the decoder must do it (16-bit -> high byte, low-bit grey scaled to 0..255,
alpha blended over black as (c * a + 127) // 255). cases.txt lists one file per line:
    NAME WIDTH HEIGHT ok|bad
"""
import os
import random
import struct
import sys
import zlib

CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}


def chunk(kind, data, bad_crc=False):
    body = kind + data
    crc = zlib.crc32(body) & 0xffffffff
    return struct.pack(">I", len(data)) + body + struct.pack(">I", crc ^ (1 if bad_crc else 0))


def pack_row(samples, depth):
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


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    return a if pa <= pb and pa <= pc else b if pb <= pc else c


def filter_row(f, line, prev, bpp):
    out = bytearray(len(line))
    for i in range(len(line)):
        a = line[i - bpp] if i >= bpp else 0
        b = prev[i]
        c = prev[i - bpp] if i >= bpp else 0
        pred = [0, a, b, (a + b) // 2, paeth(a, b, c)][f]
        out[i] = (line[i] - pred) & 0xff
    return bytes([f]) + bytes(out)


def scanlines(w, ctype, depth, pixels, filters):
    bits = CHANNELS[ctype] * depth
    bpp = max(1, bits // 8)
    stride = (w * bits + 7) // 8
    prev = bytes(stride)
    raw = bytearray()
    for y, row in enumerate(pixels):
        line = pack_row([s for px in row for s in px], depth)
        raw += filter_row(filters[y % len(filters)], line, prev, bpp)
        prev = line
    return bytes(raw)


def png(w, h, ctype, depth, pixels, palette=None, trns=None, filters=(0, 1, 2, 3, 4), splits=(), level=9,
        before=b"", after=b"", raw=None, bad_crc=False, iend=True, zdata=None):
    """splits: sizes of the first IDAT chunks (the rest goes in one more). before/after: extra chunk bytes
    around the IDATs. raw/zdata: replace the scanlines / the zlib stream (for damaged files)."""
    if raw is None:
        raw = scanlines(w, ctype, depth, pixels, filters)
    z = zdata if zdata is not None else zlib.compress(raw, level)
    out = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, depth, ctype, 0, 0, 0))
    if palette is not None:
        out += chunk(b"PLTE", b"".join(bytes(c) for c in palette))
    if trns is not None:
        out += chunk(b"tRNS", trns)
    out += before
    pos = 0
    for n in splits:
        out += chunk(b"IDAT", z[pos:pos + n])
        pos += n
    out += chunk(b"IDAT", z[pos:], bad_crc)
    out += after
    if iend:
        out += chunk(b"IEND", b"")
    return out


def reference(ctype, depth, pixels, palette=None, trns=None):
    """The expected R,G,B bytes (see the module doc)."""
    key = None
    if trns is not None and ctype in (0, 2):
        key = struct.unpack(">%dH" % (len(trns) // 2), trns)

    def to8(s):
        return s >> 8 if depth == 16 else s * 255 // ((1 << depth) - 1) if depth < 8 else s

    out = bytearray()
    for row in pixels:
        for px in row:
            if ctype == 3:
                i = px[0]
                r, g, b = palette[i] if i < len(palette) else (0, 0, 0)
                a = trns[i] if trns is not None and i < len(trns) else 255
            elif ctype == 0:
                r = g = b = to8(px[0])
                a = 0 if key is not None and px[0] == key[0] else 255
            elif ctype == 2:
                r, g, b = (to8(s) for s in px)
                a = 0 if key is not None and tuple(px) == tuple(key) else 255
            elif ctype == 4:
                r = g = b = to8(px[0])
                a = to8(px[1])
            else:
                r, g, b, a = (to8(s) for s in px)
            out += bytes(c if a == 255 else (c * a + 127) // 255 for c in (r, g, b))
    return bytes(out)


def random_pixels(rng, w, h, ctype, depth, pal_n=None, smooth=False):
    """Mostly random samples; smooth=True gives gradients (compressible, longer LZ77 matches)."""
    top = (pal_n if ctype == 3 else 1 << depth) - 1
    rows = []
    for y in range(h):
        row = []
        for x in range(w):
            if smooth:
                px = tuple(((x * 7 + y * 3 + c * 50) * (top + 1) // 256) % (top + 1) for c in range(CHANNELS[ctype]))
            else:
                px = tuple(rng.randint(0, top) for _ in range(CHANNELS[ctype]))
            row.append(px)
        rows.append(row)
    return rows


def main():
    outdir = sys.argv[1]
    os.makedirs(outdir, exist_ok=True)
    rng = random.Random(1234)
    cases = []

    def good(name, w, h, ctype, depth, pixels=None, palette=None, trns=None, **kw):
        if pixels is None:
            pixels = random_pixels(rng, w, h, ctype, depth, len(palette) if palette else None)
        with open(os.path.join(outdir, name + ".png"), "wb") as f:
            f.write(png(w, h, ctype, depth, pixels, palette, trns, **kw))
        with open(os.path.join(outdir, name + ".rgb"), "wb") as f:
            f.write(reference(ctype, depth, pixels, palette, trns))
        cases.append(f"{name} {w} {h} ok")

    def bad(name, data):
        with open(os.path.join(outdir, name + ".png"), "wb") as f:
            f.write(data)
        cases.append(f"{name} 0 0 bad")

    def palette(n):
        return [(rng.randint(0, 255), rng.randint(0, 255), rng.randint(0, 255)) for _ in range(n)]

    # Every colour type / bit depth pair (width 37: rows end in partial bytes at 1/2/4 bits)
    for depth in (1, 2, 4, 8, 16):
        good(f"grey{depth}", 37, 19, 0, depth)
    for depth in (8, 16):
        good(f"rgb{depth}", 37, 19, 2, depth)
        good(f"ga{depth}", 37, 19, 4, depth)
        good(f"rgba{depth}", 37, 19, 6, depth)
    for depth in (1, 2, 4, 8):
        good(f"pal{depth}", 37, 19, 3, depth, palette=palette(1 << depth))

    # tRNS: palette alpha (fewer entries than the palette), colour keys at full precision
    good("pal8_trns", 37, 19, 3, 8, palette=palette(200), trns=bytes(rng.randint(0, 255) for _ in range(150)))
    good("pal4_trns", 37, 19, 3, 4, palette=palette(16), trns=bytes([0, 128, 255, 7]))
    px = random_pixels(rng, 37, 19, 0, 2)
    px[3][5] = (2,)
    good("grey2_key", 37, 19, 0, 2, pixels=px, trns=struct.pack(">H", 2))
    px = random_pixels(rng, 37, 19, 0, 16)
    px[0][0] = (0x1234,)
    px[0][1] = (0x1235,)        # same high byte, not the key: stays opaque
    good("grey16_key", 37, 19, 0, 16, pixels=px, trns=struct.pack(">H", 0x1234))
    px = random_pixels(rng, 37, 19, 2, 8)
    px[1][1] = (10, 20, 30)
    good("rgb8_key", 37, 19, 2, 8, pixels=px, trns=struct.pack(">HHH", 10, 20, 30))
    px = random_pixels(rng, 37, 19, 2, 16)
    px[2][2] = (1000, 2000, 3000)
    good("rgb16_key", 37, 19, 2, 16, pixels=px, trns=struct.pack(">HHH", 1000, 2000, 3000))

    # Odd shapes
    good("one_pixel", 1, 1, 6, 16)
    good("one_row", 300, 1, 0, 1)
    good("one_column", 1, 50, 3, 2, palette=palette(4))
    # A palette index past the palette: black
    px = [[(0,), (1,), (3,)]]
    good("pal_index_past_end", 3, 1, 3, 2, pixels=px, palette=[(255, 0, 0), (0, 255, 0)])

    # The zlib stream cut into IDAT chunks of awkward sizes, including empty ones
    good("split_idat", 37, 19, 2, 8, splits=(1, 1, 0, 2, 7, 0, 13, 100))
    good("split_every_byte", 13, 5, 6, 8, splits=(1,) * 200)
    # Stored (level 0) and fast (level 1) deflate blocks
    good("stored_blocks", 37, 19, 6, 8, level=0)
    good("fast_blocks", 37, 19, 6, 8, level=1)
    # Ancillary chunks before and after the image data are skipped
    good("ancillary", 37, 19, 2, 8, before=chunk(b"tEXt", b"Comment\0hello") + chunk(b"zzZz", bytes(5000)),
         after=chunk(b"tIME", bytes(7)))
    # Single filters on every row, smooth content
    for f in range(5):
        good(f"filter{f}", 64, 32, 6, 8, pixels=random_pixels(rng, 64, 32, 6, 8, smooth=True), filters=(f,))
    # Big enough (1.4 MB of scanlines) for the 32 KB window to wrap ~40 times, compressible content
    good("window_wrap", 700, 500, 6, 8, pixels=random_pixels(rng, 700, 500, 6, 8, smooth=True))

    # ---- damaged files
    pix = random_pixels(rng, 20, 10, 2, 8)
    raw = scanlines(20, 2, 8, pix, (0, 1, 2, 3, 4))
    ok = png(20, 10, 2, 8, pix)
    bad("bad_idat_crc", png(20, 10, 2, 8, pix, bad_crc=True))
    bad("bad_filter", png(20, 10, 2, 8, pix, raw=raw[:61] + bytes([5]) + raw[62:]))      # row 1 filter byte
    bad("truncated", ok[:len(ok) // 2])
    bad("no_iend", png(20, 10, 2, 8, pix, iend=False))
    bad("missing_plte", png(4, 4, 3, 8, [[(0,)] * 4] * 4))
    bad("too_much_data", png(20, 10, 2, 8, pix, raw=raw + raw[:61]))
    bad("too_little_data", png(20, 10, 2, 8, pix, raw=raw[:-61]))
    z = bytearray(zlib.compress(raw, 9))
    z[-1] ^= 0xff
    bad("bad_adler", png(20, 10, 2, 8, pix, zdata=bytes(z)))
    bad("trns_with_alpha", png(4, 4, 6, 8, [[(1, 2, 3, 4)] * 4] * 4, trns=bytes(6)))
    bad("unknown_critical", png(20, 10, 2, 8, pix, before=chunk(b"ABCD", b"x")))
    bad("zlib_garbage", png(20, 10, 2, 8, pix, zdata=bytes(rng.randint(0, 255) for _ in range(300))))

    with open(os.path.join(outdir, "cases.txt"), "w") as f:
        f.write("\n".join(cases) + "\n")


if __name__ == "__main__":
    main()
