# Bridge: flow control

Bandwidth, how often the master polls, and how bursty Bluetooth audio reaches the Teensy's fifo without overflowing it or confusing drift correction. Part of the [bridge spec](../bridge.md).

## Bandwidth

- **Each transfer** is 1024 bytes, which takes 0.82 ms at a 10 MHz SPI clock. The bus tops out at about 1200 transfers per second.
- **Stream audio** needs 44 100 × 4 bytes = 176.4 KB/s.
  - At one 128-frame block per transfer, that's 345 transfers per second. Audio then uses about 28% of the bus, and each transfer has about 480 bytes free for control.
  - At 249 frames per transfer, the bus can carry about 300 000 frames per second: 6.8× real time. That headroom is what lets the master catch up after a Bluetooth gap.

### Audio per transfer

Audio per transfer varies: it's A = ⌊(1004 − B − 8) / 4⌋ frames, where B is the bytes the pending batch takes (see [Packing](reliability.md#packing)).

| Batch in the frame | B | A (frames) | Real time, back to back at 10 MHz |
|---|---|---|---|
| none | 0 | 249 | 6.8× |
| 4 params | 96 | 225 | 6.1× |
| 41 params (full) | 984 | 3 | 0.08× |
| 249 MIDI events | 1004 | 0 | 0 |

A full batch stops audio for one round trip, about 2 ms. The fifo holds 200 ms, so that's harmless as long as batches aren't sent back to back for long. The master should cap a batch at about 256 bytes while streaming, which still leaves 185 frames (5×).

## Polling

The master runs a transfer:
- **Back to back:** while it holds more than one block of audio, or a reliable batch is unacked.
- **Every 2.9 ms (the audio block period):** while streaming, otherwise.
- **Every 10 ms:** when idle. That keeps MIDI latency under about 10 ms (plus up to one audio block) and the stats flowing.
- **Immediately:** when new MIDI or settings arrive, rather than waiting for the next slot.
- **After 200 µs:** if READY is low, it retries then.

## Audio and backpressure

A2DP delivers audio in bursts. An SBC packet is about 20 ms (880 frames), and gaps of 50–100 ms are normal. The Teensy fifo is the jitter buffer: there are 7 564 frames (171 ms) between `kTargetFill` and `kFifoFrames` (see the [engine](../../teensy/lib/engine/README.md)).

1. **Forward bursts as they arrive.** The ESP32 keeps a **hold buffer of 32 KB (8 192 frames, 186 ms)**, enough for one burst after a long gap. (It was 16 KB, 93 ms, at first; bursts of 100 ms or more overflowed that in the host sim.) While it holds audio and credit allows, it sends `audio.frames` of up to 249 frames per transfer, back to back. A burst of 880 frames goes over in 4 transfers, about 3.3 ms.
2. **Never fill ahead of the source.** The ESP32 only forwards what Bluetooth has delivered. It doesn't pre-fill the Teensy's fifo, so the fifo level follows the phone's clock against the I2S clock, which is what drift correction needs to see.
3. **Credit guards against overflow.** Every slave frame reports `credit` = `kFifoFrames − fifo.size()`. The value is up to two transfers old, so the master subtracts the frames it has sent since. It never sends more frames than that estimate. Ignore credit from a reply whose `seq` equals the previous reply's: it's a backstop re-send and its credit is stale.
4. **On overflow, drop the oldest audio.** If the hold buffer is full, for example because the Teensy stalled, the ESP32 drops the oldest audio it holds. A2DP can't be paused. On the Teensy, `push()` drops whatever doesn't fit, as a safety net.
5. **Starting and track changes.** On start and after a flush, the engine buffers up to `kTargetFill` before playing. That's 200 ms of latency, already part of the engine design.

**Control traffic** rides in the same transfers as audio, with no separate channel. `synth.param` and `fx.param` are absolute values, so sending the latest value is always correct.

Drift correction is built for bursty arrival: it follows a smoothed fill against a reference learned in the first 2 s of playback, so bursts up to 180 ms don't trigger corrections (see the [engine README](../../teensy/lib/engine/README.md#sources) and [Open questions](open-questions.md#closed)).
