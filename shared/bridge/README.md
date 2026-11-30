# bridge

The core of the ESP32 ↔ Teensy link in [docs/bridge.md](../../docs/bridge.md). Plain C++17 with no Arduino or ESP-IDF headers, shared by both firmwares and the host build.

| File | What |
|---|---|
| `crc32.*` | CRC-32/ISO-HDLC with a compile-time table |
| `frame.*` | 16-byte header, `encode`/`decode`, `encodeTransfer` (pads to 1024), LE helpers, `nextRseq` |
| `message.*` | `MessageWriter`/`MessageReader`: the type/n/body container with 4-byte padding |
| `packer.*` | `FramePacker`: the reliable batch first, then `audio.frames` fills the rest |
| `stream_parser.*` | Finds frames in a byte stream and resyncs after a bad CRC (sockets, captures) |
| `transport.h` | `MasterTransport` / `SlaveTransport` |
| `loopback.*` | `LoopbackLink`: both ends in memory, with READY, one-transfer lag, overrun count and fault hooks |

Not here yet: message bodies (other than `audio.frames`), the reliable-batch state machine, the Teensy dispatcher, and the SPI transports.

## Use

- **Tests:** `make -C shared/bridge test` builds and runs the unit tests with ASan and UBSan.
- **Teensy:** `teensy/platformio.ini` has `lib_extra_dirs = ../shared`. `#include "bridge/frame.h"` and similar pulls the library in.
- **ESP32:** add `lib_extra_dirs = ../shared` to `esp32/platformio.ini`. The app is C (`main.c`), so call into the bridge through a C++ file that exposes `extern "C"` functions, and list that file in `src/CMakeLists.txt` `SRCS`. A build that does this has been checked.
