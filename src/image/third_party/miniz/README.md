# miniz inflater (vendored)

The zlib inflater ("tinfl") of [miniz](https://github.com/richgel999/miniz), used by the streaming PNG decoder
(`src/image/png_stream.c`) to decompress IDAT data in small pieces through a 32 KB window.

| File | Origin |
|---|---|
| `miniz_tinfl.c`, `miniz_tinfl.h`, `miniz_common.h` | miniz 3.0.2, unmodified (`https://raw.githubusercontent.com/richgel999/miniz/3.0.2/<file>`) |
| `LICENSE` | miniz's MIT license, unmodified |
| `miniz.h`, `miniz_export.h` | written for this project: minimal stand-ins for the headers miniz's own build provides |

Why a vendored copy and not the inflater in the ESP32-S31 ROM (`esp_rom`'s `miniz.h`): the ROM holds miniz 1.x,
which predates several fixes for malformed input (miniz ChangeLog: a heap overflow into the output buffer and
reads of uninitialised memory in `tinfl_decompress`). PNG files on the SD card are untrusted, and the same code
then runs in the host tests (`tests/png_stream_test.sh`).

The public functions are renamed with a `png_` prefix in `miniz.h` so they cannot clash with the ROM's
`tinfl_*` symbols. Only `png_tinfl_decompress` is used; the linker drops the rest. About 4 KB of flash.

To update: replace the three miniz files with the same files of a newer miniz release, keep the two stand-ins,
and run `sh tests/png_stream_test.sh`.
