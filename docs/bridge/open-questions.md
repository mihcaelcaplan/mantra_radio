# Bridge: open questions

Decisions the bridge spec hasn't settled yet, and deliberate differences from earlier drafts. Part of the [bridge spec](../bridge.md).

- **Drift correction under bursty arrival (confirmed; fix owned by mantra-radio-ae):** a burst moves the fifo fill by about 880 frames, against a ±1 024-frame slack band, so bursts trigger drop and repeat corrections that aren't real clock drift. Measured in the ESP32 host sim (`esp32_sim` → `dummy_peer` running the real `Engine` on a simulated I2S clock), 5 s of streaming:
  - smooth arrival: 0 drops, 0 repeats, fifo steady at about 8 950 frames;
  - 60 ms bursts (2 646 frames each): about 374 frames dropped and 10 repeated by drift correction, all spurious, since the sim has no real clock drift;
  - no underruns, no hold-buffer drops and 0 bad frames in either case.

  Reproduce with `make -C esp32/host run BURST=60`. The engine needs a smoothed fill level (or a wider slack while streaming) before bursty A2DP will play cleanly. See [Flow control](flow-control.md).
- **`fx.order`:** the changelog drafts an ordered effect list with bypass flags. There's no API for it yet, so this spec leaves it out; the order is fixed at chorus, delay, reverb. Reserved type: `0x51`.
- **`midi.event` layout:** structured 4-byte events, as in the changelog, rather than raw MIDI bytes through `midi::Parser`. They map one-to-one onto `midi::Event`, and they hold no parser state across lost frames. SysEx isn't carried.
- **Header size:** 16 bytes, to fit `rseq` and `rack`. That makes the payload cap 1004, not the 1008 the review suggested with a 12-byte header, and `audio.frames` max 249 frames, not 250. See [Framing](framing.md).
- **Teensy SPI slave driver:** there's no official one. Options are register-level LPSPI with DMA, or a community library such as TSPISlave. Re-arming within the 200 µs READY retry window is unproven.
- **SPI clock:** 10 MHz is a guess. The real ceiling depends on wire length and the slave's DMA. Measure it on the bench; at 4 MHz audio alone would use about 70% of the bus at one block per transfer.
- **Bluetooth sample rate:** A2DP sources may send 48 kHz. Either the ESP32 resamples to 44.1 kHz, or the link carries a rate and the Teensy runs I2S at 48 kHz. The engine is fixed at 44 100 today.
- **`synth.voice` thread safety:** `FmSynth::loadVoice` is audio-context only. It needs a main-loop path, such as a queued voice like `Setting` or a double buffer, before `synth.voice` can be used.
- **`stream.control` flush:** `FrameFifo` has no consumer-safe `clear()`. Flush could be done in the audio context (`skip(size())`), triggered by a flag.
- **Master volume:** decide whether `engine.gain` sets the SGTL5000 codec volume over I2C, `Engine::setGain`, or both.
- **USB MIDI out:** should the Teensy forward its USB MIDI to the ESP32 (S→M `midi.event`), so the generative layer can follow? Not specified here.
- **CRC on audio:** at a 2% CRC error rate, about 7 blocks per second would be thrown away. An alternative is to accept `audio.frames` from a frame with a bad CRC, since a click is cheaper than a gap. Decide after bench tests.
- **Telemetry rate and fields:** 100 ms is arbitrary. Decide what the web UI actually shows.
