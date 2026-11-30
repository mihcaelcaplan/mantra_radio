# Bridge: open questions

Decisions the bridge spec hasn't settled yet, and deliberate differences from earlier drafts. Part of the [bridge spec](../bridge.md).

- **Drift correction under bursty arrival (smaller than first reported; smoothing planned by mantra-radio-ae, not urgent):** a Bluetooth burst moves the fifo fill by thousands of frames at once, against a ±1 024-frame slack band, so bursts can trigger drop and repeat corrections that aren't real clock drift. In the ESP32 host sim (`esp32_sim` against `dummy_peer` or `teensy_sim --bridge`, both running the real `Engine`):
  - smooth arrival: 0 corrections;
  - 20–80 ms bursts, once `stream.control start` is sent: 0 corrections;
  - earlier runs, without `stream.control start`: about −275 to −374 frames, depending on where the burst phase fell against the start of buffering;
  - bursts of 100 ms or more overflowed the old 16 KB hold buffer; it's now 32 KB (see [Flow control](flow-control.md)).
  - with the 32 KB hold: bursts up to 150 ms are clean; 180 ms gives 353 spurious drift drops with no hold drops; 200 ms and more overflows the hold. So between 150 and 200 ms, drift correction is now the limit, not the hold buffer.

  The fix, a smoothed fill level for drift correction, is planned. Reproduce with `make -C esp32/host run BURST=60`.
- **`fx.order`:** the changelog drafts an ordered effect list with bypass flags. There's no API for it yet, so this spec leaves it out; the order is fixed at chorus, delay, reverb. Reserved type: `0x51`.
- **`midi.event` layout:** structured 4-byte events, as in the changelog, rather than raw MIDI bytes through `midi::Parser`. They map one-to-one onto `midi::Event`, and they hold no parser state across lost frames. SysEx isn't carried.
- **Header size:** 16 bytes, to fit `rseq` and `rack`. That makes the payload cap 1004, not the 1008 the review suggested with a 12-byte header, and `audio.frames` max 249 frames, not 250. See [Framing](framing.md).
- **Teensy SPI slave driver:** there's no official one. Options are register-level LPSPI with DMA, or a community library such as TSPISlave. Re-arming within the 200 µs READY retry window is unproven.
- **SPI clock:** 10 MHz is a guess. The real ceiling depends on wire length and the slave's DMA. Measure it on the bench; at 4 MHz audio alone would use about 70% of the bus at one block per transfer.
- **Bluetooth sample rate:** A2DP sources may send 48 kHz. Either the ESP32 resamples to 44.1 kHz, or the link carries a rate and the Teensy runs I2S at 48 kHz. The engine is fixed at 44 100 today.
- **Master volume:** decide whether `engine.gain` sets the SGTL5000 codec volume over I2C, `Engine::setGain`, or both.
- **USB MIDI out:** should the Teensy forward its USB MIDI to the ESP32 (S→M `midi.event`), so the generative layer can follow? Not specified here.
- **CRC on audio:** at a 2% CRC error rate, about 7 blocks per second would be thrown away. An alternative is to accept `audio.frames` from a frame with a bad CRC, since a click is cheaper than a gap. Decide after bench tests.
- **Telemetry rate and fields:** 100 ms is arbitrary. Decide what the web UI actually shows.
- **SPI mode 0 vs 1 for the LPSPI slave:** bench test. See [Transport](transport.md#spi-mode).
- **CS interrupt missing both edges:** if the Teensy's CS interrupt misses a whole transfer, READY stays high, the slave's backstop (which waits for READY to be low) never fires, and the master waits for a low-then-high READY that never comes. Unlikely; either the slave also treats "DMA moved, CS high, no edge seen" as a completed transfer, or the master accepts a READY that stayed high after a timeout. Check on the bench.

## Closed

- **`stream.control` flush:** `Engine::flush()` sets a flag; the audio context empties the fifo and goes back to buffering at its next block. Known issue, fix owned by mantra-radio-ae: as first implemented, audio pushed after the flush but before that block (for example a new track in the same frame) is discarded too.
- **`synth.voice` thread safety:** `SynthSource::postVoice()` is a one-voice mailbox, filled from the main loop and applied at the start of the next block. While a voice is still pending, `synth.voice` gets Busy (`link.error` 3).
