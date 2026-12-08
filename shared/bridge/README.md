# bridge

The core of the ESP32 ↔ Teensy link: framing, CRC-32, the message container, packing, a stream parser, the transport interfaces, an in-memory loopback, and a socket transport for host programs. Plain C++17 with no Arduino or ESP-IDF headers, shared by both firmwares and the host build.

## How it fits

```
ESP32 app ─▶ FramePacker / encode ─▶ MasterTransport ═SPI═ SlaveTransport ─▶ decode / MessageReader ─▶ Teensy dispatcher (loop())
```

The spec is [docs/bridge.md](../../docs/bridge.md) (overview) and [docs/bridge/](../../docs/bridge/). The transport contract is stated once, in [src/bridge/transport.h](src/bridge/transport.h).

## Quick usage

```cpp
uint8_t payload[bridge::kMaxPayload], tx[bridge::kTransferSize], rx[bridge::kTransferSize];
bridge::FramePacker pk(payload);
pk.addBatch(batch, batchBytes);              // reliable batch first (or nothing)
size_t sent = pk.addAudio(frames, count);    // audio fills the rest
bridge::Header h; h.seq = seq++; h.len = pk.size();
bridge::encodeTransfer(h, payload, tx);
if (master.transfer(tx, rx, 50) && bridge::decode(rx, sizeof(rx), rh, p) == bridge::DecodeError::None)
  for (bridge::MessageReader r(p, rh.len); r.next(m);) { /* dispatch m.type */ }
```

## Key API

- `encodeTransfer` / `decode`, `nextRseq`: [framing](../../docs/bridge/framing.md)
- `FramePacker::addBatch` / `addAudio`: [packing](../../docs/bridge/reliability.md#packing)
- `MasterTransport` / `SlaveTransport`, `kRearmBackstopMs`: [transport](../../docs/bridge/transport.md)
- `StreamParser`: byte-stream transports
- `LoopbackLink`: tests. `SocketMaster` / `SocketSlave`: two host processes.

## Details

### Files

| File | What |
|---|---|
| `src/bridge/crc32.*` | CRC-32/ISO-HDLC with a compile-time table (RAM1 on Teensy 4.x, where `.rodata` lives in DTCM) |
| `src/bridge/frame.*` | 16-byte header, `encode`/`decode` (in place supported), `encodeTransfer` (pads to 1024), LE helpers, `nextRseq` |
| `src/bridge/message.*` | `MessageWriter`/`MessageReader`: the type/n/body container with 4-byte padding |
| `src/bridge/protocol.h` | Message types, wire ids and body codecs (`bridge::msg`): hello, error, stream, MIDI, params, stats, status, firmware update (`fw.*`), and the host-only `sim.clock` (0x70) |
| `src/bridge/packer.*` | `FramePacker`: the batch must go first and may not hold audio, then `audio.frames` fills the rest |
| `src/bridge/stream_parser.*` | Finds frames in a byte stream and resyncs after a bad CRC |
| `src/bridge/transport.h` | `MasterTransport` / `SlaveTransport` and the transport contract |
| `src/bridge/loopback.*` | `LoopbackLink`: both ends in memory, with READY, one-transfer lag, overrun count, and fault hooks (a dropped transfer arrives as zeros) |
| `host/socket_transport.*` | `SocketMaster` / `SocketSlave` over a Unix socket. READY is a 1-byte token, plus the 20 ms backstop. POSIX only, so it's outside `src/` and PlatformIO never builds it for the boards. |

### Not built yet

A shared reliable-batch state machine (the Teensy dispatcher in `teensy/lib/bridge_slave` and `esp32/host/esp32_sim` each have their own for now), and the ESP32 SPI master.

### Use

- **Tests:** `make -C shared/bridge test` builds and runs the core and socket tests with ASan and UBSan.
- **Host programs:** add `-I shared/bridge/src -I shared/bridge/host` and compile `src/bridge/*.cpp` plus `host/socket_transport.cpp`. See `esp32/host/Makefile` (`esp32_sim` and `dummy_peer`).
- **Teensy:** `teensy/platformio.ini` has `lib_extra_dirs = ../shared`. `#include "bridge/frame.h"` and similar pulls the library in.
- **ESP32:** add `lib_extra_dirs = ../shared` to `esp32/platformio.ini`. The app is C (`main.c`), so call into the bridge through a C++ file that exposes `extern "C"` functions, and list that file in `src/CMakeLists.txt` `SRCS`. A build that does this has been checked.
