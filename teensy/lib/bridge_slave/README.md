# bridge_slave

The Teensy side of the ESP32 bridge, above the transport. It decodes each frame the ESP32 sends, applies the messages to the engine and synth, and builds the reply. Plain C++: the board and `teensy_sim --bridge` run the same code. Spec: [docs/bridge.md](../../../docs/bridge.md).

## How it fits

```
 SlaveTransport ──poll()──▶ BridgeSlave::service() ──▶ Engine (fifo, source, gain, tone)
 (SPI on the board,                │                 └▶ SynthSource (MIDI, settings, voice)
  socket or loopback on host) ◀─arm()── reply: hello, link.error batch, stats, credit
```

Everything runs in `loop()`. Board-specific parts come in through `BridgePlatform`: the audio-interrupt lock, `millis()` and CPU usage.

## Quick usage

```cpp
BridgeSlave slave(transport, engine, synth, platform, "teensy41");
slave.begin();           // setup(): arm the first reply (link.hello)
slave.service();         // loop(): poll, dispatch, arm the next reply
```

## Key API

- `BridgeSlave::begin()`, `service()`, `linked()`, `stats()`.
- `BridgePlatform`: `lockAudio()`/`unlockAudio()` (AudioNoInterrupts on the board), `millis()`, `cpuPercent()`.
- `bridge_protocol.h`: message type ids, `synth.param`/`fx.param` ids and body codecs, in namespace `bridge::msg`. It has no engine or Teensy types, so it can move into `shared/bridge`, where the ESP32 side could use it too.

## Details

- **Handshake:** before the master's `link.hello`, every reply carries `link.hello` and everything else is ignored. A master hello resets both batch counters. A reliable batch with an unexpected `rseq` means a reset on one side, so the dispatcher drops back to saying hello.
- **Reliable batches:** a new `rseq` is applied, a duplicate is skipped (its unreliable messages still apply), and R messages in a frame without RELIABLE are ignored. Our own batch carries `link.error` 2 and 3 and is resent until the master's `rack` matches.
- **Engine:** setters run inside `lockAudio()`. `stream.control` start saves the current source and stop restores it; flush calls `Engine::flush()`, which the audio context carries out at its next block. An explicit `engine.source` clears the saved source.
- **Synth:** `midi.event` is all or nothing: every event is checked, and queue room for all of them, before any is posted. `synth.param` and `fx.param` call the `SynthSource` setters; a full queue answers Busy. `synth.voice` goes through `SynthSource::postVoice()`, a one-voice mailbox the audio context picks up.
- **While another source plays:** the engine calls `SynthSource::idle()` each block, so settings and MIDI keep draining instead of backing up into Busy. Note-ons are dropped then; note-offs and controllers apply.
- **Telemetry:** `engine.stats` and `synth.status` go out every 100 ms, and in the reply after `status.request`. `credit` is in every reply.
- **RAM:** about 4 KB of static buffers (RX, TX, our batch, pending errors), plus about 1 KB of stack while unpacking `audio.frames`.

Tests: `make -C teensy/host test` runs `host/bridge_slave_test.cpp`, which plays the ESP32 by hand over `LoopbackLink`. End to end against the ESP32 host sim:

```sh
teensy/host/build/teensy_sim --bridge /tmp/mr.sock --source stream > out.raw &
esp32/host/build/esp32_sim --sock /tmp/mr.sock --seconds 5
```

`--source stream` stands in for `stream.control start` until `esp32_sim` sends it.
