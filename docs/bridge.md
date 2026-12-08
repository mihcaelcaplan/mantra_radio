# Bridge

The link between the ESP32 and the Teensy: Bluetooth audio, MIDI, settings and telemetry over one SPI bus. This page is the overview; each section links to the full spec in [docs/bridge/](bridge/). Read [Host simulation](host-simulation.md) first for the Bridge/Transport shape and its rules.

Status: draft, revision 2, after the first implementability review. Message names follow the bridge vocabulary in the development changelog; the repo wins where the two disagree. Implementation status:
- **Shared core** ([`shared/bridge`](../shared/bridge/README.md)): framing, CRC, parser, packing, message codecs, transports, and `bridge::Master`, the ESP32 side of the protocol, including settings (`set()`) and MIDI (`sendMidi()`).
- **Teensy side** ([`teensy/lib/bridge_slave`](../teensy/lib/bridge_slave/README.md), `teensy/src/spi_slave.*`): builds and runs on host. On the bench, the link test passes at 1–20 MHz and the tone build streams with no bad frames.
- **ESP32 firmware side** (`esp32/src`): the SPI master and bridge task run on the bench (link test and tone build). Bluetooth A2DP not yet run on hardware.
- **Host sims:** `esp32_sim` against `teensy_sim --bridge` or `dummy_peer`, and on macOS `esp32_live` against `teensy_live --bridge` to play the synth live through the link (see [Host simulation](host-simulation.md)).

## Shape

```
 ESP32 (SPI master)                                 Teensy 4.1 (SPI slave)
 ┌───────────────────┐   SCK, MOSI, MISO, CS   ┌───────────────────┐
 │ bridge::Master    │────────────────────────▶│ bridge::Slave     │
 │  └ MasterTransport│◀──────── READY ─────────│  └ SlaveTransport │
 └───────────────────┘                         └───────────────────┘
```

The ESP32 starts every transfer; the Teensy raises READY when it has a reply ready. On the Teensy, interrupts only move READY and flag that a transfer finished. `loop()` decodes and dispatches, so audio, MIDI and settings all enter the engine from the main loop.

## In one paragraph each

**[Transport](bridge/transport.md).** Every transfer is exactly 1024 bytes each way, full duplex, with one frame per direction. The slave's reply lags by one transfer. READY goes high only in `arm()` and low when CS falls. Every transfer completes an RX, and a 20 ms backstop re-raises READY if a transfer was missed, so the link can't stall. Implementations: SPI on hardware, an in-memory loopback for tests, and a Unix socket for two-process host runs. The page also lists the pins.

**[Framing](bridge/framing.md).** A 16-byte little-endian header (magic "MR", version, flags, `seq`, `rseq`, `rack`, `credit`, `len`), up to 1004 bytes of payload, then a CRC-32 (zlib). The payload is a run of messages, each with a 4-byte header and padded to 4 bytes.

**[Messages](bridge/messages.md).** Link control (`link.hello`, `link.error`, `link.log`), audio (`audio.frames`, `stream.control`), `midi.event`, engine control, typed `synth.param` and `fx.param` settings with stable ids, `synth.voice`, and telemetry (`engine.stats`, `synth.status`). Each maps to one Teensy API call. A message is reliable (R) or unreliable (U).

**[Reliable delivery](bridge/reliability.md).** R messages travel in stop-and-wait batches numbered by `rseq` and acked by a cumulative `rack`, so nothing is lost or applied twice. Packing rule: the pending batch goes in first, and audio fills the rest.

**[Flow control](bridge/flow-control.md).** Audio needs 176.4 KB/s. The bus carries up to 6.8× that, which lets the ESP32 forward Bluetooth bursts from a 186 ms hold buffer, back to back. The Teensy fifo is the jitter buffer. `credit` keeps the ESP32 from overflowing it.

**[Errors](bridge/errors.md).** Bad frames are discarded and counted. Lost audio is never resent, and drift correction absorbs it. Lost control is resent by reliable delivery. A `link.hello` handshake checks versions and restarts the batch counters after a reset.

**[Teensy dispatcher and RAM](bridge/teensy-dispatcher.md).** The thread rules for each engine and synth target, the 2.9 ms `loop()` budget, and the RAM cost: about 6 KB static on the Teensy and about 36 KB on the ESP32.

**[Bring-up](bring-up.md).** The bench checklist that answers the hardware questions: wiring, flash order, link test (SPI mode and clock), tone and settings over the bridge, and a results table.

**[Open questions](bridge/open-questions.md).** Drift correction under bursts, the SPI clock, the Teensy SPI slave driver, 48 kHz Bluetooth, `synth.voice` thread safety, fifo flush, and others.

## Key numbers

| | |
|---|---|
| Transfer | 1024 B each way, full duplex |
| Header / max payload / CRC | 16 B / 1004 B / 4 B (CRC-32/ISO-HDLC) |
| Max per frame | 249 audio frames, or 249 MIDI events, or 41 params |
| SPI clock | 10 MHz (a guess; measure on the bench). 0.82 ms per transfer |
| Audio | 44.1 kHz stereo int16, 176.4 KB/s. 28% of the bus at one block per transfer; up to 6.8× real time when catching up |
| Batch round trip | about 2 transfers, about 2 ms |
| ESP32 hold buffer | 32 KB (8 192 frames, 186 ms) |
| Teensy fifo | 16 384 frames (371 ms), 200 ms target fill |
| READY backstop | 20 ms (`kRearmBackstopMs`) |
| RAM | Teensy about 6 KB static (2 KB of it RAM2). ESP32 about 36 KB |
