# Bridge: Teensy dispatcher and RAM

Where bridge messages enter the Teensy firmware, which thread rules apply to each target, and what the bridge costs in RAM on both boards. Part of the [bridge spec](../bridge.md). The pins are in [Transport](transport.md#pins).

Implemented in [`teensy/lib/bridge_slave`](../../teensy/lib/bridge_slave/README.md) (`BridgeSlave`, shared by the board and `teensy_sim --bridge`) and `teensy/src/spi_slave.*` (the LPSPI3 slave transport, not yet run on hardware).

## Context

The bridge dispatcher runs in `loop()`, never in an interrupt:

1. Interrupts only move READY and mark the RX buffer complete.
2. `loop()` calls `SlaveTransport::poll()`, decodes the frame, and dispatches each message.
3. It builds the next reply and hands it over with `arm()`. The reply carries `credit`, `rack`, any due `engine.stats`, and the outgoing batch.

That makes the bridge the single producer for `Engine::fifo()`, the `SynthSource` MIDI queue (shared with USB MIDI, also read in `loop()`), and the settings queue. The rules per target:

| Target | How the dispatcher calls it |
|---|---|
| `Engine::fifo().push()` | directly: lock-free SPSC, the audio ISR is the consumer |
| `SynthSource::post()`, `set*()`, `postVoice()` | directly: main-loop safe queues and a one-voice mailbox. While another source plays, the engine calls `SynthSource::idle()` each block, so they keep draining instead of backing up into Busy. |
| `Engine::setSource()`, `setGain()`, `setToneFrequency()`, `setToneAmplitude()` | inside `AudioNoInterrupts()` / `AudioInterrupts()`. These are plain fields the audio ISR reads, so they're main-loop only. |
| `Engine::stats()`, `fifo().size()`, `buffering()` | read inside `AudioNoInterrupts()`, as `printStats()` in `main.cpp` does |

The engine-side rules are also in the [engine README](../../teensy/lib/engine/README.md), and the queue rules in the [midi README](../../teensy/lib/midi/README.md).

`loop()` has to come round at least once per 2.9 ms audio block while streaming.
- Nothing on the bridge path may block or print.
- The existing `Serial.printf` calls in `main.cpp` (in `setSource()` and `printStats()`) run only on serial commands. Over USB serial they fit in the budget, but they must not move onto the bridge path.

## RAM, Teensy

About 6 KB, all static and none of it heap. Nothing grows at run time.

| Buffer | Size | Where |
|---|---|---|
| RX DMA | 1024 B | `DMAMEM`, 32-byte aligned, cache invalidated before reading |
| TX DMA | 1024 B | `DMAMEM`, 32-byte aligned, cache flushed before arming |
| RX copy handed to `poll()` | 1024 B | RAM1 |
| Reply being built | 1024 B | RAM1. Not needed if the dispatcher builds the payload in place: `encode()` supports a payload at `out + kHeaderSize`. |
| Outgoing reliable batch (`link.error`) | 1024 B | RAM1 |
| CRC-32 table | 1 KB | RAM1 (`const`): on Teensy 4.x `.rodata` is placed in DTCM, not flash |

`DMAMEM` buffers are static RAM2. They come out of the same 512 KB as the heap, before the heap starts, so they reduce the roughly 120 KB of heap left after the fx buffers by 2 KB (see [lib/fx](../../teensy/lib/fx/README.md)). Audio goes straight from the RX copy into `Engine::fifo()`, with no extra buffer. The fifo (64 KB) and the synth queues already exist and aren't counted here.

## RAM, ESP32

About 36 KB of internal RAM. That's the 32 KB audio hold buffer, TX and RX transfer buffers (2 KB, DMA-capable), and the outgoing reliable batch plus pending coalesced settings (2 KB). The Bluetooth stack's own buffers are outside the bridge.
