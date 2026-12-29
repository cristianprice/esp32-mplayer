#!/bin/sh
# Host test for src/video/mp4.c on real clips: makes small MP4/MOV files with ffmpeg, lists their packets with
# ffprobe as the reference, then runs tests/mp4_test.c on them (twice: with tiny table windows, which forces a
# window refill every few samples, and with the default size). Needs ffmpeg/ffprobe (libx264 optional).
#   sh tests/mp4_test.sh            (from the repository root)
set -e
D=$(mktemp -d)
trap 'rm -rf "$D"' EXIT
V="-f lavfi -i testsrc=size=360x360:rate=15"
A="-f lavfi -i sine=frequency=440:sample_rate=44100"
gen() { ffmpeg -nostdin -y -loglevel error "$@"; }

gen $V -t 2 -c:v mjpeg "$D/end.mp4"                              # index (moov) after the data: ffmpeg default
gen $V -t 2 -c:v mjpeg -movflags +faststart "$D/fast.mp4"        # index first
gen $V -t 2 -c:v mjpeg "$D/clip.mov"                             # QuickTime: 'jpeg' sample entry
gen $V $A -t 2 -c:v mjpeg -c:a aac "$D/aac.mp4"                  # with an AAC track
gen $V $A -t 2 -c:v mjpeg -c:a pcm_s16le "$D/pcm.mov"            # with a PCM track
gen $V $A -t 2 -c:v mjpeg -c:a pcm_s16be -ac 2 "$D/twos.mov"     # big-endian stereo PCM
gen $V $A -t 2 -c:v mjpeg -c:a libmp3lame "$D/mp3.mp4"           # MP3 in MP4 (needs libmp3lame)
gen $V -t 1 -c:v mpeg4 "$D/mpeg4.mp4"                            # rejection: MPEG-4 Part 2
gen $V -t 1 -c:v libx264 "$D/h264.mp4" || echo "no libx264: H.264 rejection test skipped"
gen $V -t 1 -c:v libx265 "$D/h265.mp4" 2>/dev/null || echo "no libx265: H.265 rejection test skipped"

# Reference packet lists: duration,size,pos per line (ffprobe's field order)
for f in end.mp4 fast.mp4 clip.mov aac.mp4; do
    ffprobe -v error -select_streams v:0 -show_entries packet=duration,size,pos -of csv=p=0 "$D/$f" > "$D/${f%.*}.v.csv"
done
ffprobe -v error -select_streams a:0 -show_entries packet=duration,size,pos -of csv=p=0 "$D/aac.mp4" > "$D/aac.a.csv"

for win in 24 2048; do
    cc -Wall -Wextra -Werror -O1 -Isrc/video -DMP4_WIN_BYTES=$win tests/mp4_test.c src/video/mp4.c -o "$D/t"
    "$D/t" "$D"
done
echo "mp4 tests passed"
