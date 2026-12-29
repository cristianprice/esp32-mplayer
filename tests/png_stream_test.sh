#!/bin/sh
# Host tests for the image decoders: src/image/png_stream.c (streaming PNG, with the vendored miniz inflater)
# and src/image/image_decode.c (PNG/BMP to RGB565, interlaced PNG through LVGL's lodepng), under ASan/UBSan.
#   - tests/image_decode_test.c on the tiny fixtures of tests/image_fixtures.h;
#   - tests/png_stream_test.c on the files of tests/gen_png_cases.py (every PNG variant, damaged files) and on
#     PNGs made by ffmpeg, among them 4000x3000 and 1920x1080 pictures scaled into 360x360, each checked
#     against ffmpeg's own decode.
# Needs python3, ffmpeg, and managed_components/lvgl__lvgl (fetched by the first firmware build).
#   sh tests/png_stream_test.sh          (from the repository root)
set -e
L=managed_components/lvgl__lvgl
[ -d "$L" ] || { echo "run a firmware build first (needs $L)"; exit 1; }
D=$(mktemp -d)
trap 'rm -rf "$D"' EXIT

F="-g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all"
LV="-DLV_CONF_SKIP -DLV_USE_LODEPNG=1 -DLODEPNG_NO_COMPILE_DISK -DLODEPNG_NO_COMPILE_ENCODER -I$L"
# Third-party code without -Werror: lodepng has unused functions in LVGL's configuration
cc $F $LV -w -c $L/src/libs/lodepng/lodepng.c -o "$D/lodepng.o"
cc $F -w -c src/image/third_party/miniz/miniz_tinfl.c -o "$D/tinfl.o"
W="-Wall -Wextra -Werror"
cc $F $LV $W -c tests/lvgl_stubs.c -o "$D/stubs.o"
cc $F $LV $W -Isrc/image -c src/image/image_decode.c -o "$D/image_decode.o"
cc $F $W -Isrc/image -c src/image/png_stream.c -o "$D/png_stream.o"
OBJ="$D/image_decode.o $D/png_stream.o $D/tinfl.o $D/lodepng.o $D/stubs.o"

cc $F $LV $W -Isrc/image -Itests tests/image_decode_test.c $OBJ -o "$D/image_decode_test"
( cd "$D" && ./image_decode_test )

python3 tests/gen_png_cases.py "$D/cases"

# ffmpeg-made PNGs (names start with ff_, apart from the hand-built ones): ffmpeg's encoder with -pred mixed picks the best row filter per row (all five appear)
C="$D/cases"
gen() { ffmpeg -nostdin -y -loglevel error "$@"; }
: > "$C/ffcases.txt"
ref() {  # name kind(rgb|rgba|rgba64): ffmpeg's decode of NAME.png as the reference
    case $2 in rgb) P=rgb24 ;; rgba) P=rgba ;; *) P=rgba64le ;; esac
    gen -i "$C/$1.png" -f rawvideo -pix_fmt $P "$C/$1.$2"
}
ff() {   # name w h pixfmt reference-kind [filter]; testsrc2 needs even sizes
    gen -f lavfi -i "testsrc2=size=$2x$3" -vf "${6:-null},format=$4" -frames:v 1 -pred mixed "$C/$1.png"
    ref $1 $5
    echo "$1 $2 $3 $5" >> "$C/ffcases.txt"
}
ff ff_big_rgb24 4000 3000 rgb24 rgb                                     # 12 Mpixel photo-size picture
ff ff_hd_rgba64 1920 1080 rgba64be rgba64 "format=rgba,colorchannelmixer=aa=0.6"   # 16-bit, half transparent
ff ff_gray16 640 480 gray16be rgba64
ff ff_ya8 642 478 ya8 rgba "format=rgba,colorchannelmixer=aa=0.3"
ff ff_monob 646 402 monob rgba                                       # 1-bit: rows end in a partial byte
# 8-bit palette with a transparent entry (palettegen reserves one; the encoder writes tRNS). palettegen waits
# for the end of its input, so the source must be finite: one frame.
gen -f lavfi -i "testsrc2=size=800x600:rate=1:duration=1" -vf "format=rgba,colorchannelmixer=aa=0.5,split[a][b];[a]palettegen[p];[b][p]paletteuse" \
    -frames:v 1 -pred mixed "$C/ff_pal8.png"
ref ff_pal8 rgba
echo "ff_pal8 800 600 rgba" >> "$C/ffcases.txt"

cc $F $LV $W -Isrc/image tests/png_stream_test.c $OBJ -o "$D/png_stream_test"
"$D/png_stream_test" "$C"
echo "image tests passed"
