#!/bin/sh
# Host test for src/video/avi.c on real clips: makes small AVI files with ffmpeg (MJPEG video with PCM, 8-bit
# PCM, MP3 and AAC sound, and one without sound), lists their packets with ffprobe as the reference, then runs
# tests/avi_test.c on them. Needs ffmpeg/ffprobe with libmp3lame. The C test also walks a synthetic OpenDML
# (multi-RIFF) file it builds itself.
#   sh tests/avi_test.sh            (from the repository root)
#   AVI_BIG=1 sh tests/avi_test.sh  also makes a real OpenDML file of about 1.2 GB with ffmpeg (raw video +
#                                   PCM, about a minute; needs 1.3 GB free in $TMPDIR) and checks every chunk
#                                   of all its RIFF parts against ffprobe
set -e
D=$(mktemp -d)
trap 'rm -rf "$D"' EXIT
V="-f lavfi -i testsrc=size=360x360:rate=15"
A="-f lavfi -i sine=frequency=440:sample_rate=44100"
gen() { ffmpeg -nostdin -y -loglevel error "$@"; }

gen $V $A -t 2 -c:v mjpeg -c:a pcm_s16le -ac 2 "$D/pcm.avi"     # 16-bit stereo PCM
gen $V $A -t 2 -c:v mjpeg -c:a pcm_u8 "$D/u8.avi"               # 8-bit (unsigned) mono PCM
gen $V $A -t 2 -c:v mjpeg -c:a libmp3lame "$D/mp3.avi"          # MP3
gen $V $A -t 2 -c:v mjpeg -c:a aac "$D/aac.avi"                 # raw AAC frames (tag 0x00FF)
gen $V -t 1 -c:v mjpeg "$D/silent.avi"                          # no sound track

# Reference packet lists: pts_time,size,pos per line
for f in pcm u8 mp3 aac; do
    ffprobe -v error -select_streams v:0 -show_entries packet=pts_time,size,pos -of csv=p=0 "$D/$f.avi" > "$D/$f.avi.v.csv"
    ffprobe -v error -select_streams a:0 -show_entries packet=pts_time,size,pos -of csv=p=0 "$D/$f.avi" > "$D/$f.avi.a.csv"
done

BIG=
if [ -n "$AVI_BIG" ]; then
    # ffmpeg's AVI muxer starts a new RIFF 'AVIX' list every 1 GB: 48 s of 640x480 BGR24 at 25 fps is 1.1 GB
    gen -f lavfi -i testsrc=size=640x480:rate=25 $A -t 48 -c:v rawvideo -pix_fmt bgr24 -c:a pcm_s16le "$D/big.avi"
    ffprobe -v error -select_streams v:0 -show_entries packet=pts_time,size,pos -of csv=p=0 "$D/big.avi" > "$D/big.avi.v.csv"
    ffprobe -v error -select_streams a:0 -show_entries packet=pts_time,size,pos -of csv=p=0 "$D/big.avi" > "$D/big.avi.a.csv"
    BIG=big
fi

cc -Wall -Wextra -Werror -O1 -Isrc/video tests/avi_test.c src/video/avi.c -o "$D/t"
"$D/t" "$D" $BIG
echo "avi tests passed"
