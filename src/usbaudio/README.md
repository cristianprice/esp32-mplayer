# USB audio (USB sound card)

The player shows up on a PC as a USB Audio Class 2.0 speaker, plus a HID "consumer control" device whose
media keys (Play/Pause, Next, Previous) are the USB audio screen's buttons. Windows 10 (1703 and later),
Windows 11, Linux and macOS have both class drivers built in, so no driver is installed.

## Files

| File | What it does |
|---|---|
| `usb_audio.c/.h` | Public API, TinyUSB task, audio-class callbacks (rate, volume, mute, stream start/stop), PM lock |
| `usb_desc.c/.h` | Device, configuration (high and full speed), qualifier, string and HID report descriptors |
| `usb_media_keys.c/.h` | Media keys: `usb_audio_media_key()` queues a key, the TinyUSB task sends press + release |
| `uac_core.c/.h` | Drift FIFO and dB/percent volume mapping. No ESP-IDF code; host test in `tests/uac_core_test.c` |
| `tusb_config.h` | TinyUSB configuration (the managed `espressif/tinyusb` component reads it from its include path) |

The screen is `src/ui/ui_usbaudio.c`; playback is `play_usb()` in `src/audio/audio.c`.

## Hardware

The ESP32-S31 has two USB controllers, each with its own PHY:

- **USB-Serial/JTAG** on GPIO33/34: flashing and the serial console, USB-C **notch down**.
- **USB-OTG** (Synopsys DWC2, high speed only, internal UTMI PHY on dedicated pads, module pins 44/45):
  this sound card, USB-C **notch up**.

The board wires the two USB-C data pairs (A6/A7 and B6/B7) to the two controllers separately, so the cable
orientation selects the controller. This comes from the schematic net names; it has not been measured.
The UTMI PHY setup never touches the USB-Serial/JTAG PHY, so flashing keeps working with USB audio on.
The OTG port enumerates at high speed (480 Mbit/s). Behind a full-speed-only hub it falls back to full
speed, and the descriptors cover both.

## USB topology

```
PC --ISO OUT (adaptive, 16-bit stereo)--> Input Terminal 1 --> Feature Unit 2 (master mute, volume) --> Output Terminal 3 (speaker)
                                          Clock Source 4: 44.1 / 48 kHz, set by the PC
AudioControl interrupt IN endpoint: tells the PC when the volume was changed on the device

Interface 2 (outside the audio function's IAD): HID, no boot protocol, interrupt IN endpoint 0x83
  report = one 16-bit Consumer Page usage: 0xCD Play/Pause, 0xB5 Next Track, 0xB6 Previous Track, 0 = released
```

- VID:PID `303A:4014` (Espressif VID; TinyUSB-style PID for audio + HID. It was `303A:4010` while the device
  was audio only: Windows binds drivers per VID:PID, so the PID changes with the set of interfaces).
  Product "ESP32 Media Player"; the serial number is the chip's MAC address. The HID interface is named
  "ESP32 Media Player Controls".
- One packet per microframe at high speed (bInterval 1, at most 28 bytes), one per frame at full speed (at
  most 196 bytes).
- Adaptive synchronisation, with no feedback endpoint: the device follows the PC's clock.
- Volume range -60 dB to 0 dB in 1/16 dB steps. Volume percent maps to dB as `40*log10(p/100)`, so dB
  tracks the output's percent-squared gain curve, and percent to dB to percent round-trips exactly.
  A PC volume change sets the player volume, which also applies to local playback and Bluetooth.

## Data path and clock drift

1. USB interrupt (`tud_audio_rx_done_isr`): the packet goes from TinyUSB's small internal FIFO into an
   8192-frame (170 ms at 48 kHz) PSRAM ring. This happens only while the audio task plays USB audio;
   otherwise the packet is dropped.
2. Audio task (`play_usb`): it reads 240 frames at a time and passes them to `output_write()`, which sends
   them to the DAC or to Bluetooth (resampled to 44.1 kHz).
3. The PC's sample clock and the device's I2S clock differ by up to a few hundred ppm. `uac_fifo_read`
   smooths the ring's fill level and resamples by linear interpolation, at most +-2000 ppm, to hold the
   level near 1920 frames (40 ms). Playback starts once 1920 + 1440 frames are buffered; the 1440 frames
   fill the DAC's DMA ring at once. On an underrun the reader outputs silence and waits for the prefill
   again. On an overflow the writer drops the newest samples.
   The host test simulates 10 minutes at +-1000/500/100/0 ppm, with and without bursty delivery. It
   checks that there are no underruns or overflows and that the correction settles at the simulated
   drift.

## Behaviour

- **Starting a stream:** when the PC opens the stream (alt setting 0 to 1), the player stops the current
  track or radio station and opens the USB audio screen. The stopped track is not resumed later. A local
  track started while the PC keeps its stream open plays normally. The next stream start takes over again,
  or tap the middle (play) button on the USB audio screen, which takes the PC's stream back in that case.
- **Ending a stream:** USB playback ends when the PC closes the stream, suspends, is unplugged, or sends
  nothing for 1 s.
- **Knob:** while USB audio plays, the knob turns the volume and the device notifies the PC (UAC2
  interrupt message, then GET CUR).
- **Mute:** a PC mute zeroes the samples and keeps the player volume.
- **Pause:** pausing (Bluetooth headphone button) silences the stream; resuming continues with fresh data.
- **Media keys:** while a PC is connected (configured, not suspended), the USB audio screen shows previous /
  play-pause / next buttons. Each tap sends one key stroke over the HID interface: a report with the usage,
  then, as soon as the PC has collected it (one 16 ms interrupt interval), a release report, so the PC never
  sees a held key. The UI only queues the key (an atomic); the TinyUSB task sends it within one poll
  (`POLL_MS`, 50 ms). The PC routes media keys to the player that has focus (Windows: the media session
  shown in the volume flyout; Linux desktops: MPRIS through the desktop's key handling). The middle button is
  Play/Pause for the PC, except when the PC streams and the device plays something else (or was stopped):
  then it takes the PC's stream back (`audio_play_usb()`), as the play/stop button did before. No volume
  keys: the PC's slider already is the device volume, they would change it twice. The knob has no push
  button, so there is no knob shortcut.
- **Reopening the screen:** after Back there is no menu entry for the USB audio screen; it opens again at the
  next stream start. A home-menu entry would need `src/ui/ui_home.c`.
- **On/Off:** Settings **USB: On/Off** is saved. Off disconnects from the bus right away and releases the
  light-sleep lock. The task, the PHY and the 32 KB ring stay allocated until reboot; TinyUSB has no clean
  re-init on this port.

## Cost

- Flash: 34 KB (firmware 3208340 -> 3242516 bytes).
- Internal RAM: 2.8 KB static (91216 -> 94032 bytes): TinyUSB device state, the DWC2 endpoint table and the
  audio endpoint buffers (DMA-capable), plus this module's small buffers. Present even when USB audio is off.
- Media keys (HID interface) on top of that: 88 bytes of static internal RAM (TinyUSB's HID interface state
  12 B and its three 8-byte endpoint/control buffers 24 B, DMA-capable; the other-speed configuration copy
  grows by 25 B; 5 B in `usb_media_keys.c`; the screen's button pointers; alignment) and 2.4 KB of flash
  (measured with `esp_idf_size --diff`, firmware 3149486 -> 3151922 bytes flash, DIRAM .bss + .data
  95664 -> 95752 bytes).
- Once enabled: a 6 KB task stack and the 32 KB ring, both in PSRAM, plus an estimated 0.8 KB of internal heap
  (task control block about 0.35 KB, which FreeRTOS keeps internal; interrupt, PHY handle, PM lock; not measured).
- Power: while enabled, the UTMI PHY is on and an `ESP_PM_NO_LIGHT_SLEEP` lock is held. Light sleep would
  drop the device off the bus.

## Testing on a PC

Setup:

1. Flash as usual (notch down).
2. On the device, open Settings and tap **USB: On**.
3. Turn the USB-C plug over (notch up) and connect it to the PC.
4. The serial log is only available notch down. To watch logs while testing, use a second cable on another
   board, or use the on-screen status. The status should read "Connected, not playing".
5. Unplug or turn down the headphones or speaker before the first connect: the PC may set its remembered
   volume on the device as soon as it connects.
6. If enumeration or streaming is unreliable, retry with Settings **Power: Performance**. CPU frequency
   scaling (Auto/Saver) next to the USB controller has not been verified.
7. Check the Settings screen: the Power and USB buttons share a row 252 px wide, which should clear the
   brightness arc.

### Windows 10/11

1. Settings > System > Sound > Output: choose **Speakers (ESP32 Media Player)**. Device Manager should list
   it under "Sound, video and game controllers" (driver `usbaudio2.sys`) without a yellow mark.
2. Device properties > Advanced: try "16 bit, 44100 Hz" and "16 bit, 48000 Hz". Click **Test** for each;
   the beeps should come out of the device's speaker or DAC output.
3. Play music for at least 10 minutes. The device should switch to the USB audio screen showing
   "Playing from PC" and the rate. There should be no clicks or dropouts.
4. Move the Windows volume slider and press mute. The device arc and percentage should follow, and
   "Muted" should appear.
5. Turn the knob. The Windows volume flyout or slider should follow; if it does not, note this, since the
   device side still works.
6. Pause playback in the PC player. The screen should show "Connected, not playing" within about 1 s
   (Windows may keep the stream open for a few seconds).
7. Connect Bluetooth headphones on the device. Sound should move to them, and the screen should show
   "Bluetooth".
8. Sleep the PC, then unplug the cable. The device should return to "Waiting for a PC..." and must not hang.
9. In Settings, tap **USB: Off**. The device should disappear from Windows.

### Linux

1. Run `lsusb`. It should show `303a:4014 ... ESP32 Media Player`.
2. Run `cat /proc/asound/cards`. It should list the "ESP32 Media Player" card. Run `aplay -l` for its card
   number N.
3. Run `speaker-test -D plughw:N -c 2 -r 48000 -t sine`, then the same with `-r 44100`. Check for
   continuous, click-free sound.
4. Run `amixer -c N scontrols` to find the volume control's name (probably "PCM" or "Speaker"; PCM below).
   Run `amixer -c N set PCM 50%`; the device arc should move. Turn the knob, then run `amixer -c N get PCM`
   again; the value should have changed. Run `alsamixer -c N` to watch it live.
5. Run `pw-play` or `paplay` on a long file and select the device in pavucontrol or GNOME Settings > Sound.
   Repeat the 10-minute listening test.
6. In `dmesg`, check for usb/snd-usb-audio errors. `cat /proc/asound/cardN/stream0` should show the
   playback interface as ADAPTIVE, S16_LE, 2 channels, rates 44100 and 48000.

### Media keys

Windows 10/11:

1. Device Manager > Human Interface Devices should list "HID-compliant consumer control device" (and "USB
   Input Device") without a yellow mark, next to the speaker.
2. Start a player that supports media keys (Spotify, Groove/Media Player, a YouTube tab in Chrome or Edge,
   VLC). On the device's USB audio screen tap **play/pause**: the PC player pauses and the volume flyout's
   media panel shows it paused; tap again to resume. Tap **next** and **previous**: the track changes.
3. With the PC connected but nothing playing ("Connected, not playing"), tap **play**: the last player
   resumes and the device starts playing its sound.
4. Stop the USB sound on the device by playing a local track while the PC keeps streaming, then open the USB
   audio screen again (it opens at the next stream start): the middle button shows play and takes the stream
   back instead of sending a key.
5. Hold nothing: a single tap must give exactly one track change (no auto-repeat).

Linux:

1. `lsusb -v -d 303a:4014` shows interface 2, class 3 (HID). `sudo evtest` lists "esp32-mplayer ESP32
   Media Player Controls" (or similar); select it and tap the buttons: `KEY_PLAYPAUSE`, `KEY_NEXTSONG`,
   `KEY_PREVIOUSSONG`, each a press (value 1) followed by a release (value 0).
2. With a desktop session, the keys control the MPRIS player (`playerctl status` shows the change), e.g.
   with `mpv --input-media-keys=yes` or Spotify.

### Memory

Serial console (notch down), `mem` command: compare boots with **USB: Off** and with USB left on (it starts
at boot; the PC side is then unplugged, which is fine). Internal free should differ by about 1 KB and PSRAM
free by about 38 KB.