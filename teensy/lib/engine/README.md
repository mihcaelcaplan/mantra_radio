# engine

The Teensy audio engine as plain C++: no Arduino, no Teensy Audio library, no hardware. Once per audio block it renders 128 frames of stereo 16-bit audio from one source (silence, a test tone, the synth, or the Bluetooth stream) and applies a master gain. The same code runs on the board and on host.

## How it fits

```
 USB / bridge MIDI ──▶ SynthSource (lib/synth) ──┐
 bridge audio ──▶ Engine::fifo() ────────────────┼──▶ Engine::render() ──▶ I2S ──▶ codec
 test tone ──────────────────────────────────────┘    (gain)
```

- **On the board:** an `AudioStream` node in `teensy/src/main.cpp` calls `Engine::render()` from the audio interrupt and sends the result to I2S.
- **On host:** `teensy/host/main.cpp` calls it on a simulated I2S clock (see [Host simulation](../../../docs/host-simulation.md)).
- **Audio over the bridge:** the bridge dispatcher pushes it into `fifo()` (see the [bridge overview](../../../docs/bridge.md)).

Files: `engine.h` / `engine.cpp` (`Engine`, plus `BlockRenderer`, the interface any block source implements) and `frame_fifo.h` (`FrameFifo<N>`, a lock-free single-producer / single-consumer ring of stereo frames).

## Quick usage

```cpp
static Engine engine;
static SynthSource synth;              // lib/synth, a BlockRenderer

engine.setSynth(&synth);
engine.setSource(Engine::Source::Synth);   // main loop, under AudioNoInterrupts()

// audio interrupt, once per block:
engine.render(left, right);            // fills Engine::kBlock frames
```

## Key API

- `render(int16_t* l, int16_t* r)`: audio interrupt only. Fills one block.
- `setSource(Source)`: `Silence`, `Tone`, `Synth` or `Stream`. Main loop.
- `setSynth(BlockRenderer*)`: renderer for `Source::Synth`. Setup.
- `setGain(0..1)`: master trim. Main loop.
- `fifo()`: the stream FIFO. The bridge pushes frames into it.
- `stats()`, `buffering()`: underruns, drift corrections, buffering state.

Full table under Details.

## Details

### Format

| | |
|------|------|
| Sample rate | 44,100 Hz (`Engine::kSampleRate`) |
| Block | 128 frames per `render()` call (`Engine::kBlock`), about 2.9 ms. Must match `AUDIO_BLOCK_SAMPLES` on the board. |
| Samples | `int16_t`, stereo, separate left and right arrays |

### Sources

`setSource()` picks one:

| Source | Plays |
|------|------|
| `Silence` | Zeros. |
| `Tone` | A sine for bring-up. `setToneFrequency(hz)`, `setToneAmplitude(0..1)`. |
| `Synth` | The `BlockRenderer` given to `setSynth()` (in the firmware, `SynthSource` from `lib/synth`). Not owned; null plays silence. |
| `Stream` | Frames the bridge pushes into `fifo()` (Bluetooth audio from the ESP32). |

The `Stream` source buffers to 200 ms (`kTargetFill`, 8,820 frames) before it starts, and again after an underrun. The FIFO holds 16,384 frames (about 371 ms). Clock drift between the phone and the I2S clock is absorbed by dropping or repeating a single frame. No resampler. `flush()` (for a track skip) discards only what was pushed before the call, at the next block whatever the source, so the new track's first frames survive.

Drift correction reads a smoothed fill level against a learned reference, not the raw fill against the target. Bluetooth audio arrives in bursts: after a radio gap A2DP can deliver up to about 180 ms of audio at once, which swings the raw fill by thousands of frames. Where that sawtooth sits relative to the target depends on the bursts' phase when buffering ended, by up to half a burst. Reading the raw fill against a fixed ±1,024-frame band corrected hundreds of times in a few seconds of bursty input, and each correction is an audible click. Real drift is tens of ppm, a few frames a second, so correction can be slow:

- **Learned reference:** for the first 2 s of playback (`kLearnBlocks`) nothing is corrected. The mean fill over that window becomes the reference. For smooth arrival it equals the target, so smooth streams behave as before.
- **Smoothing:** after that, a moving average of the fill with a time constant of about 1 s (`kSmoothBlocks`) is held within ±1,024 frames (`kSlack`) of the reference.
- **Rate:** at most one corrected frame per 8 blocks (`kCorrectEvery`), 43 frames a second. That follows clock errors up to about 975 ppm.
- **Low-water guard:** if the lowest fill of the last 1–2 s drops under 512 frames (`kLowWater`, about 12 ms), the engine repeats a frame at that rate, whatever the band says. Large bursts can put the sawtooth's trough near empty, and slow negative drift would otherwise walk it into an underrun.

`host/engine_test.cpp` checks this, with a producer that forwards bursts as fifo room allows, like the ESP32 with credit:
- Bursts of 880 to 7,938 frames (20–180 ms) at four phases each, for 2 minutes: no corrections and no underruns.
- ±200 ppm (smooth, and with 60–180 ms bursts) and ±800 ppm for 15 minutes: no underruns, and no more corrections than the drift itself.
- A level shift after learning is corrected.

**Known limit:** if arrival changes mid-stream, from smooth to 180 ms bursts, the sawtooth settles at a different level than the learned one. That costs 0 to about 3,100 corrections over the next 2 minutes, depending on phase, at up to 43 a second. Re-learning the reference when the fill's swing changes would fix it, at some risk of masking real drift; it's not done.

### Public API

| Call | Context | Does |
|------|------|------|
| `render(int16_t* l, int16_t* r)` | Audio interrupt | Fills `kBlock` frames from the current source, then applies the gain. |
| `setSource(Source)` / `source()` | Main loop | Switching to `Stream` restarts buffering. |
| `setSynth(BlockRenderer*)` | Setup | Renderer for `Source::Synth`. |
| `setGain(0..1)` / `gain()` | Main loop | Software master trim, Q15. On the board the codec does volume; on host this is the whole volume control. |
| `fifo()` | Bridge (producer) | The stream FIFO: `push(const Frame*, n)` returns how many frames fit; the rest are dropped. |
| `stats()` | Main loop | `blocks`, `underruns`, `dropped`, `repeated` (drift corrections). |
| `buffering()` | Main loop | True while the stream is filling to its target. |

`BlockRenderer` has one method, `render(int16_t* left, int16_t* right)`, which fills `Engine::kBlock` frames.

### Threading and ISR rules

- `render()` and every `BlockRenderer::render()` run in the audio interrupt: no allocation, no blocking, no locks, no logging.
- `FrameFifo` is single producer, single consumer: the bridge pushes from one context, `render()` pops. A second producer needs its own FIFO.
- The setters (`setSource`, `setGain`, tone settings) write plain fields that `render()` reads on its next block. They aren't queued. Call them from the main loop only.
- Construct anything that allocates (a synth, effect buffers) at startup, never in `render()`.

### Effects

`Engine` has no effects stage, by design. The chorus, delay and reverb from `lib/fx` run inside `SynthSource` and apply to the synth only. The Bluetooth stream (`Stream`) and `Tone` always play dry.

The effect buffers take about 383 KB of heap. See [lib/fx](../fx/README.md) ("Memory and headroom") for what's left.

### Metering on the board

`pio run -e teensy41_meter -t upload` builds the firmware with `-D MANTRA_METER`. Once a second it prints over Serial how many cycles each `render()` takes (min, average, max, and as a percentage of the 2.9 ms block) and how much heap is free. The `?` serial command in the normal build also prints stats.

### Testing on host

```sh
make -C teensy/host test   # engine, effects and synth tests, with ASan + UBSan
make -C teensy/host run    # 440 Hz tone through ffplay
```

`host/engine_test.cpp` covers FIFO wraparound, tone and gain, stream buffering, drift correction (level shifts, bursts up to 180 ms at four phases, ±200 and ±800 ppm, a smooth-to-bursty change), flush keeping audio pushed after it, rebuffering after an underrun, and the synth hook. To stream a file through the engine with a drifting producer clock:

```sh
teensy/host/build/teensy_sim --in song.wav --ppm 200 \
  | ffplay -f s16le -ar 44100 -ch_layout stereo -nodisp -
```
