# ESP32-S31 Media Player (GUITION JC3636F118)

Firmware for the GUITION JC3636F118 "ESP32-S31 1.8 inch Rotary Screen" board: a round-display media
player and desktop gadget built with PlatformIO, ESP-IDF 6.1.1 (pioarduino platform) and LVGL 9.

## Device capabilities (verified with esptool and bring-up tests)

| Item | Detail |
|---|---|
| MCU | ESP32-S31NRV16, dual core up to 320 MHz, Wi-Fi 6, Bluetooth 5.4 (Classic + BLE) |
| Memory | 512 KB HP SRAM, 32 KB LP SRAM, 8 MB PSRAM, 16 MB flash |
| Display | 1.8" round-look IPS, 360x360, ST77916 over QSPI, RGB565 |
| Touch | CST816 capacitive (I2C) |
| Input | Rotary knob (one pulse per detent, no push button) |
| Storage | TF card slot, 4-bit SDMMC |
| Audio | PCM5100A DAC (I2S), PDM microphone |
| Haptics | DRV2605L vibration motor driver |
| USB-C | Notch down = serial/flash (`/dev/ttyACM0`); notch up = file transfer / USB audio |
| Power | 5 V, about 1.3 W; TP4055 LiPo charger; GPIO55 senses the 5V rail through a 15k/10k divider (= battery voltage only when USB is unplugged) |

No RTC chip is known on the board, so the clock needs Wi-Fi (SNTP) to get the time after every power-up.

Chip quirks: ADC only supports 0 dB attenuation and 17-bit width; PDM RX works only on I2S port 0, which
the DAC also uses, so mic and DAC cannot run at the same time.

## Implemented features

- **UI**: LVGL 9 on the round display, touch and knob share one focus group; orange-on-black theme with
  border-only buttons (selected item filled orange with a black icon).
- **Home menu**: radial ring of 10 entries (Library, Radio, Video, Photos, Clock, Timer, Wi-Fi, FTP, Bluetooth,
  Settings), each a cartoon outline icon in its own colour inside a matching ring; the highlighted entry gets a
  thicker ring and a glow instead of a fill. Icon sources are `assets/icons/*.svg` (colours in `icons.tsv`);
  `tools/gen_icons.py` renders them into `src/ui/icons/` (46 px RGB565A8 C arrays in flash).
- **Settings**: brightness arc, power mode, USB audio on/off, screen-off timeout, free/total space of the SD card.
  The USB pill has two parts: **USB: On/Off** toggles the USB sound card, the **>** (chevron) on its right opens
  the USB audio screen, whose Back button returns to Settings.
- **Power saving**: dims after inactivity, then turns the screen off; the wake touch is swallowed.
- **Power modes** (Settings, tap to cycle, saved): CPU speed scales with load and the chip light-sleeps when idle.
  - Auto: 80-320 MHz, light sleep allowed.
  - Saver: 40-160 MHz (320 MHz during video and network transfers), light sleep allowed.
  - Performance: fixed 320 MHz, no light sleep.

  Light sleep only happens with the screen off, nothing playing, no FTP client connected and no Wi-Fi scan
  running (an FTP server with no client does not keep the chip awake), and never while USB is
  connected (keeps the serial console and flashing working). Touch and knob wake the device. Per-core CPU load
  is logged every 30 s.
- **Status bar**: Wi-Fi icon and battery level (percent from a LiPo discharge curve, smoothed; a charge icon on
  USB power, where the level cannot be read); tapping the Wi-Fi icon opens the Wi-Fi screen.
- **Wi-Fi**: scan, select network, on-screen keyboard for the password, credentials saved, auto-reconnect.
- **Wi-Fi setup from a phone** (captive portal): Wi-Fi screen > "Set up from phone". The device opens its own
  network `mplayer-XXXX` (last MAC bytes, shown on screen) and the phone's "sign in to network" page pops up
  by itself (or browse to `192.168.4.1`): pick a network or type a hidden one, enter the password, Connect.
  The credentials are saved like the keyboard ones; the page and the round screen show progress. On success
  the setup network closes after 8 s; on failure it stays up for another try. Cancel (or leaving the screen)
  closes it at once, and it closes by itself after 10 minutes without a phone.
  - The setup network is open (no password), like the anonymous FTP server: it only exists while the screen
    is open, takes at most 2 devices, but the home Wi-Fi password crosses it unencrypted. Use it where
    nobody is sniffing, or use the on-screen keyboard.
  - Inside: Wi-Fi runs AP+STA only while the portal is up; a small DNS server answers every name with the
    device address and an HTTP server redirects the OS connectivity probes (Android `/generate_204`, Apple
    `/hotspot-detect.html`, Windows `/connecttest.txt`, `/ncsi.txt`, ...) to the page; DHCP also announces
    the page (RFC 8910). When the device joins the home network the access point moves to that channel,
    so the phone may briefly lose the page: the round screen always shows the result.
- **FTP server**: anonymous read/write on the SD card (passive and active modes, up to 3 connections, idle
  connections closed after 5 minutes). Switched on/off from the FTP screen (off by default); the choice is saved
  and the server starts by itself whenever Wi-Fi connects and stops when it disconnects. Files the player has
  open (current track or video) cannot be deleted, renamed or overwritten: the client gets `450 File is in use`.
  FatFs's own lock table (`CONFIG_FATFS_FS_LOCK`) backs this up for every open file. An upload cut short (Wi-Fi
  lost, server switched off) is deleted rather than left truncated. Card I/O is done in 8 KB pieces at a lower
  task priority than audio/video so large transfers do not starve playback.
- **Library and audio playback**: browse the SD card and tap a track to play it through the onboard DAC.
  Supported: MP3, AAC (`.aac`), M4A (AAC/ALAC, `moov` before `mdat` only), FLAC, WAV (PCM/ADPCM/G.711,
  8-32 bit), OGG Vorbis and Opus (`.ogg`, `.oga`, `.opus`). The other playable files of the folder are
  queued in Library order and play one after another; Now Playing has previous, play/pause, stop and next
  and shows the queue position. Embedded ID3 JPEG or PNG cover art is shown behind the controls.
  During playback the knob adjusts volume and wakes the screen if needed. Connect headphones at a low
  volume before starting playback.
- **Clock**: digital time and date with a seconds arc; time set via SNTP (time zone EET/EEST) once Wi-Fi
  is connected.
- **Timer**: set hours/minutes/seconds with the knob or touch (or 1/5/10 min presets), start, pause, cancel;
  the remaining time shrinks a rim arc. It keeps counting with the screen closed or off. When time is up the
  screen wakes with a "Time's up" overlay, the DAC beeps (stopping any music) and the motor buzzes, for up to
  60 s; a tap or knob turn dismisses it. The last duration is remembered.
- **Photos**: list of the JPEG, PNG and BMP files in `/pic` on the SD card; pick one to view it (prev/next
  buttons, tap for next) or start a slideshow (6 s per photo; folders may mix formats). JPEG is decoded with
  esp_jpeg (large photos downscaled while decoding). PNG and BMP go through `src/image/` and are downscaled to
  fit 360x360 by averaging, keeping the aspect ratio with black bars. PNG is streamed (`png_stream.c`): the
  file is read in 4 KB pieces, inflated through a 32 KB window (vendored miniz inflater) and each row goes
  straight into the scaler, so any size up to 16384 pixels a side works in about 100 KB of PSRAM, e.g. a
  4000x3000 photo or a 1920x1080 screenshot (decoding takes a while for such pictures: it reads and inflates the
  whole file). Palette, grey, alpha (blended over black), tRNS and 16-bit files work. Adam7-interlaced PNGs
  (rare) still go through LVGL's lodepng, decoded whole (about 8 bytes per pixel in PSRAM): an interlaced one
  larger than the free PSRAM allows (about 1-1.5 Mpx) shows "Image too large (WxH)", and interlaced 16-bit
  files are refused.
  BMP: uncompressed 1/4/8/16/24/32-bit, any size. Undecodable files show the reason and the file name.
- **Video**: Motion-JPEG `.avi` (frame rate from the header; OpenDML files over 1 GB, which ffmpeg and cameras
  write as several RIFF parts, play through all parts), `.mp4`/`.mov`/`.m4v` (each frame timed from the
  sample table; index at the start or end of the file), both up to 2 GB, as the C library's 32-bit file
  offsets cannot seek further (larger files are refused with a message), although the parsers handle 64-bit
  offsets, and raw `.mjpeg`/`.mjpg` (25 fps,
  no sound), listed from `/video` and `/mjpeg` or opened from the Library. MP4s with H.264, H.265 or other
  codecs show "MP4 with H.264 isn't supported - convert to MJPEG" with the ffmpeg command below instead of
  playing. Decoded by the S31's hardware JPEG codec into double-buffered RGB565. Tap shows/hides play/pause
  and Back. Frames are not scaled, so encode at 360x360, e.g.
  `ffmpeg -i in.mp4 -vf "scale=360:360:force_original_aspect_ratio=decrease,pad=360:360:(ow-iw)/2:(oh-ih)/2" -c:v mjpeg -q:v 5 -c:a libmp3lame -b:a 128k out.avi`
  (or `-c:a aac out.mp4`: ffmpeg stores MJPEG in `.mp4` as an `mp4v` entry with object type 0x6C, and in
  `.mov` as `jpeg`; both play). Motion-JPEG B (`mjpb`) and fragmented MP4 are refused.
- **Video sound, in sync**: the first audio stream plays with the picture through the normal output (DAC, or
  the Bluetooth headphones when connected): AVI with PCM (8/16-bit), MP3 or AAC; MP4/MOV with AAC (also
  HE-AAC), MP3 or PCM (`sowt`, `twos`, `lpcm`, `raw `). The sound is the master clock: each picture is shown
  when the sound reaches its time (the DAC's DMA queue and, on Bluetooth, the buffered audio plus about
  180 ms of headphone latency are taken into account), late pictures are skipped, early ones wait.
  Pause stops both. The sound is read about 2 s ahead into a PSRAM ring with its own file handle, so the SD
  card is not made to seek back and forth for every frame. MP4 edit lists are honoured (ffmpeg's AAC priming,
  1024 samples, is skipped). While a video plays the knob is the volume. Starting a video with sound stops
  the music. Files without sound, or with an unsupported sound format (e.g. AC-3, Opus, 24-bit float), play
  silently with a short "Playing without sound" note. The timer alarm interrupts the sound; the picture
  carries on silently.
- **Internet radio**: stations grouped by genre, read from `/sdcard/radio.json` (created with chill, rock and
  mixed defaults on first use; edit it over FTP). MP3, AAC/AAC+, OGG and FLAC streams over HTTP or HTTPS,
  redirects followed, song title shown from ICY metadata. A 192 KB buffer absorbs network hiccups (rim arc
  shows its fill); playback starts after 48 KB and drops reconnect automatically. Wi-Fi power save is off
  while streaming. Format:

  ```json
  [ {"name": "SomaFM Groove Salad", "genre": "Chill", "url": "http://ice1.somafm.com/groovesalad-128-mp3"} ]
  ```
- **Bluetooth headphones and speakers** (A2DP source, SBC 44.1 kHz stereo): whatever plays (Library, radio,
  the timer alarm) goes to the connected headphones or speaker instead of the DAC, which is muted meanwhile.
  Any decoder rate is resampled to 44.1 kHz. If the link drops or stops taking audio, playback carries on
  through the DAC without stopping, and moves back once the headphones are reconnected. The knob sets the
  headphones' own volume when they support AVRCP absolute volume, otherwise it scales the audio; their
  play/pause, next and previous buttons control the player. Off by default.

  To pair: open Bluetooth on the home menu, tap **Bluetooth: On**, put the headphones in pairing mode (usually
  hold the power button until the light flashes), tap **Scan** and pick them from the list (name and signal
  strength); pairing needs no PIN (legacy devices get `0000`). The device is remembered and reconnected at
  boot and when the link is lost. **Disconnect** drops the link until you pick a device again or restart
  Bluetooth; **Forget** also drops the remembered device. The status bar shows a Bluetooth icon while
  connected; tapping it opens the Bluetooth screen. While on, the Bluetooth stack holds about 54 KB of internal RAM;
  turn it off when not needed.
- **Spectrum visualiser**: Now Playing and the radio player show 32 log-spaced frequency bands (40 Hz-16 kHz)
  as radial bars around a centre disc, mirrored left and right with bass at the bottom, each with a falling
  peak marker, in red-orange to amber. It analyses the decoded audio (not the microphone) on its way to the
  output, so it works for files, radio and the alarm, on the DAC and on Bluetooth, and does not follow the
  volume knob; the bars are delayed by what is still queued in the DAC or Bluetooth buffer so they match what is
  heard. Tap the centre disc to switch between the visualiser and the dimmed cover art; the choice is saved. In
  cover mode a dim "Tap for visualiser" line shows for 3 s (when the screen opens and after each switch), as
  the radio and tracks without a cover leave the centre empty. The screens' text stays clear of the bars: the
  titles sit inside the centre disc (Now Playing: two lines, cut with "..."; radio: the station name scrolls,
  the song title takes two lines) and the headings in the bar-free gap at the top; the geometry is in
  `src/ui/ui_viz.h`. The
  analysis (1024-point FFT, Hann window, 25 frames a second, own task at low priority, all buffers in PSRAM)
  only runs while the visualiser is on screen, the screen is on and audio plays. Every 5 s while it runs the log
  shows its cost: `viz: analysis N us avg, N us max (N frames); display refresh N us avg, N us max (N frames)`.
- **USB audio** (USB sound card for a PC, USB Audio Class 2.0, no driver needed): with **USB: On** in Settings
  and the USB-C cable plugged in **notch up**, the PC sees a speaker called "ESP32 Media Player" (16-bit stereo,
  44.1 or 48 kHz). When the PC starts playing, the device stops what it was playing (the track is not resumed
  afterwards) and opens the USB audio screen: volume arc, mute, sample rate, where the sound goes (speaker/DAC
  or the Bluetooth headphones) and connection state. The PC's volume slider and mute set the device volume;
  turning the knob while it plays changes the volume and the PC's slider should follow (a UAC2 interrupt
  message, which Linux's driver handles; not yet tried on real hosts; a host that ignores it keeps its slider
  where it was, and the device side works either way). The PC's and the device's clocks drift apart slowly;
  a 170 ms PSRAM buffer with a gentle rate correction (at most 0.2 %, inaudible) absorbs it without clicks.
  A video that is playing is closed as well (the USB screen replaces it). The other way round, opening a
  video with sound stops the USB sound; the PC keeps streaming but is heard again only when it starts a new
  stream. While a PC is connected, the screen's previous / play-pause / next buttons send media keys to the PC
  (the device is also a USB HID "consumer control" device, "ESP32 Media Player Controls"), which control
  whichever player has focus there (Spotify, a browser, VLC...). When the PC streams but the device is
  playing something else, the middle button takes the PC's sound back instead. No volume keys: the volume is
  already shared through the audio class. Off by default: while on, the USB PHY stays
  powered and light sleep is blocked; **USB: Off** disconnects from the PC at once (the USB task and its
  buffer stay allocated until the next reboot). Flashing and the serial console use the other cable
  orientation (notch down) and are not affected. The USB ID is 303A:4014 (it was 4010 before the media keys:
  Windows installs the drivers again once). Cost: about 36 KB flash and 2.9 KB static internal RAM
  (TinyUSB state and endpoint buffers, also while off) plus, once enabled, a 6 KB task stack and the 32 KB
  buffer, both in PSRAM. Details and PC test steps: [src/usbaudio/README.md](src/usbaudio/README.md).
- **Haptics**: DRV2605L driver.

## Planned

Cover art from FLAC/M4A/OGG tags, seeking in videos.

## Build and flash

```
pio run                                        # incremental build
pio run -t upload                              # flash (USB-C notch down)
```

The upload and monitor port are pinned in `platformio.ini` to this board's `/dev/serial/by-id/` path, so
another board on the same host is never flashed by mistake; change it there for a different board.

With the debug console on (`DIAG_CONSOLE` in `src/diag/console.c`), commands typed into the serial monitor
drive the player and Bluetooth without the screen: `help`, `bt on`, `scan`, `list`, `connect N`, `disconnect`,
`forget`, `play /sdcard/music/song.mp3`, `radio URL`, `vol 30`, `alarm`, `ls DIR`, `sdread FILE` (reads a whole file, reports the speed), `ftp on|off`,
`power auto|saver|perf`, `mem`. `BT_DIAG` in
`src/bt/bt.c` logs the Bluetooth state changes and, every 5 s while connected, the audio counters.

`sdkconfig.defaults` only fills in options missing from the generated `sdkconfig.esp32s31_lcd180`. After pulling a
change to the defaults (e.g. `CONFIG_FATFS_FS_LOCK`), delete `sdkconfig.esp32s31_lcd180` so it is regenerated.

Host tests for the platform-independent code:

```
cc -Isrc/audio tests/id3_cover_test.c src/audio/id3_cover.c && ./a.out
cc -Isrc/audio tests/pcm_test.c src/audio/pcm.c && ./a.out
cc -Wall -Wextra -Werror -Isrc/portal tests/portal_proto_test.c src/portal/portal_proto.c && ./a.out
cc -Wall -Wextra -Werror -Isrc/audio tests/spectrum_test.c src/audio/spectrum.c -lm && ./a.out
sh tests/mp4_test.sh    # MP4/MOV demuxer on clips made by ffmpeg (needs ffmpeg + ffprobe)
sh tests/avi_test.sh    # AVI header + audio/video chunk walker on ffmpeg clips (PCM, 8-bit, MP3, AAC sound)
                        # and a synthetic OpenDML (multi-RIFF) file; AVI_BIG=1 adds a real 1.06 GB OpenDML
                        # file made by ffmpeg, checked chunk by chunk against ffprobe (needs 1.3 GB in $TMPDIR)
cc -Isrc/audio tests/avsync_test.c src/audio/avsync.c && ./a.out   # A/V clock, AAC config/ADTS, PCM order
```

Host tests for PNG/BMP decoding (need `managed_components` from a firmware build, python3 and ffmpeg; the tiny
fixtures are generated by `tests/gen_image_fixtures.py` into `tests/image_fixtures.h`, the streaming-PNG cases
by `tests/gen_png_cases.py` and ffmpeg at run time), and the USB audio FIFO:

```
sh tests/png_stream_test.sh   # image_decode_test + png_stream_test under ASan/UBSan: every PNG variant, damaged
                              # files, ffmpeg-made 4000x3000 / 1920x1080 / 16-bit / palette PNGs vs ffmpeg
cc -Wall -Wextra -Werror -Isrc/usbaudio tests/uac_core_test.c src/usbaudio/uac_core.c -lm && ./a.out   # USB audio drift FIFO
cc -Wall -Wextra -Werror -Isrc/storage tests/file_busy_test.c src/storage/file_busy.c -lpthread && ./a.out
```

## Source layout

One directory per feature under `src/`: `bus`, `display`, `touch`, `haptics`, `storage`, `input`,
`settings`, `power`, `status`, `net`, `portal` (Wi-Fi setup from a phone, see `src/portal/README.md`), `ftp`,
`library`, `audio`, `radio`, `clock`, `bt`, `usbaudio` (USB sound card and media keys, see
`src/usbaudio/README.md`), `image` (PNG/BMP decoding; streaming PNG decoder with a vendored miniz inflater in
`image/third_party/miniz`, see its README), `video` (playback engine, MP4/MOV demuxer, AVI/OpenDML parser),
`ui`, `diag`. The video sound track
lives in `audio` (`av_audio.c`: ring, decoding on the audio task, audio clock; `avsync.c`: its pure maths).
