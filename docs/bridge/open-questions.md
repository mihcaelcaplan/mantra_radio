# Bridge: open questions

Decisions the bridge spec hasn't settled yet, and deliberate differences from earlier drafts. Part of the [bridge spec](../bridge.md).

- **`fx.order`:** the changelog drafts an ordered effect list with bypass flags. There's no API for it yet, so this spec leaves it out; the order is fixed at chorus, delay, reverb. Reserved type: `0x51`.
- **`midi.event` layout:** structured 4-byte events, as in the changelog, rather than raw MIDI bytes through `midi::Parser`. They map one-to-one onto `midi::Event`, and they hold no parser state across lost frames. SysEx isn't carried.
- **Header size:** 16 bytes, to fit `rseq` and `rack`. That makes the payload cap 1004, not the 1008 the review suggested with a 12-byte header, and `audio.frames` max 249 frames, not 250. See [Framing](framing.md).
- **Teensy SPI slave driver:** there's no official one. Options are register-level LPSPI with DMA, or a community library such as TSPISlave. Re-arming within the 200 µs READY retry window is unproven.
- **SPI clock:** 10 MHz is a guess. The real ceiling depends on wire length and the slave's DMA. Measure it on the bench; at 4 MHz audio alone would use about 70% of the bus at one block per transfer.
- **Bluetooth sample rate:** A2DP sources may send 48 kHz. Either the ESP32 resamples to 44.1 kHz, or the link carries a rate and the Teensy runs I2S at 48 kHz. The engine is fixed at 44 100 today. For now the A2DP sink accepts only 44.1 kHz: a 48 kHz stream is logged as unsupported and its audio dropped.
- **Master volume:** decide whether `engine.gain` sets the SGTL5000 codec volume over I2C, `Engine::setGain`, or both.
- **USB MIDI out:** should the Teensy forward its USB MIDI to the ESP32 (S→M `midi.event`), so the generative layer can follow? Not specified here.
- **CRC on audio:** at a 2% CRC error rate, about 7 blocks per second would be thrown away. An alternative is to accept `audio.frames` from a frame with a bad CRC, since a click is cheaper than a gap. Decide after bench tests.
- **Telemetry rate and fields:** 100 ms is arbitrary. Decide what the web UI actually shows.
- **SPI mode 0 vs 1 for the LPSPI slave:** bench test. See [Transport](transport.md#spi-mode).

- **SBC decoder:** the A2DP sink uses IDF's internal SBC decoder through the legacy PCM callback, which IDF plans to remove. Move to an external SBC decoder before upgrading IDF.
## Closed

- **`stream.control` flush:** `Engine::flush()` marks the producer's position (`FrameFifo::mark()`); the audio context skips up to that mark at its next block, whatever the source, and goes back to buffering. Audio pushed after the flush, such as a new track in the same frame, survives.
- **`synth.voice` thread safety:** `SynthSource::postVoice()` is a one-voice mailbox, filled from the main loop and applied at the start of the next block. While a voice is still pending, `synth.voice` gets Busy (`link.error` 3).
- **Drift correction under bursty arrival:** drift correction now uses a learned reference (the mean fill over the first 2 s of playback), a 1 s average of the fill with a ±1 024-frame band, at most 1 frame per 8 blocks, and a 512-frame low-water guard. Bursts up to 180 ms no longer cause spurious corrections; 200 ms and more still overflow the 32 KB hold. Details and the one known limit (arrival changing from smooth to bursty mid-stream) are in the [engine README](../../teensy/lib/engine/README.md#sources).
- **CS interrupt missing both edges:** `SpiSlaveTransport::poll()` detects a stray transfer (the DMA moved, CS is idle and READY has stayed high for 2 ms) and treats it as completed. READY is held low for at least 20 µs before it is raised again, so the master always sees the low-then-high edge.
- **Drift correction when arrival changes mid-stream (accepted, not fixing):** if Bluetooth arrival changes from smooth to large bursts in the middle of a stream, the fill settles at a different level than the reference learned at the start, and drift correction makes extra corrections for a while. Accepted as is, by the user's decision. Details are under "Known limit" in the [engine README](../../teensy/lib/engine/README.md#sources).
- **ESP32 app partition:** the app outgrew the default 1 MB with Bluetooth A2DP. `esp32/partitions.csv` now has a 3 MB factory app partition (plus nvs, phy_init and a 960 KB SPIFFS `storage`). No OTA yet; OTA would split the app into two 1.5 MB slots.
