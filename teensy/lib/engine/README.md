# engine

The Teensy audio engine as plain C++: no Arduino, no Teensy Audio library, no hardware. It picks a source, renders one block of stereo 16-bit audio, and applies a master gain. The same code runs on the board and on host.

- `engine.h`, `engine.cpp`: `Engine`, plus `BlockRenderer`, the interface any block source implements.
- `frame_fifo.h`: `FrameFifo<N>`, a lock-free single-producer / single-consumer ring of stereo frames, used for audio streamed in over the bridge.

On the board, an `AudioStream` node in `src/main.cpp` calls `Engine::render()` from the audio interrupt and sends the result to I2S. On host, `host/main.cpp` calls it on a simulated I2S clock (see `docs/host-simulation.md`).

## Format

| | |
|------|------|
| Sample rate | 44,100 Hz (`Engine::kSampleRate`) |
| Block | 128 frames per `render()` call (`Engine::kBlock`), about 2.9 ms. Must match `AUDIO_BLOCK_SAMPLES` on the board. |
| Samples | `int16_t`, stereo, separate left and right arrays |

## Sources

`setSource()` picks one:

| Source | Plays |
|------|------|
| `Silence` | Zeros. |
| `Tone` | A sine for bring-up. `setToneFrequency(hz)`, `setToneAmplitude(0..1)`. |
| `Synth` | The `BlockRenderer` given to `setSynth()` (in the firmware, `SynthSource` from `lib/synth`). Not owned; null plays silence. |
| `Stream` | Frames the bridge pushes into `fifo()` (Bluetooth audio from the ESP32). |

The `Stream` source buffers to 200 ms (`kTargetFill`, 8,820 frames) before it starts, and again after an underrun. The FIFO holds 16,384 frames (about 371 ms). Clock drift between the phone and the I2S clock is absorbed by dropping or repeating at most one frame per block, only when the fill leaves a ±1,024-frame band (`kSlack`) around the target. No resampler.

## Public API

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

## Threading and ISR rules

- `render()` and every `BlockRenderer::render()` run in the audio interrupt: no allocation, no blocking, no locks, no logging.
- `FrameFifo` is single producer, single consumer: the bridge pushes from one context, `render()` pops. A second producer needs its own FIFO.
- The setters (`setSource`, `setGain`, tone settings) write plain fields that `render()` reads on its next block. They aren't queued. Call them from the main loop only.
- Construct anything that allocates (a synth, effect buffers) at startup, never in `render()`.

## Effects

`Engine` has no effects stage, by design. The chorus, delay and reverb from `lib/fx` run inside `SynthSource` and apply to the synth only. The Bluetooth stream (`Stream`) and `Tone` always play dry.

The effect buffers take about 383 KB of heap. See `lib/fx/README.md` ("Memory and headroom") for what's left.

## Metering on the board

`pio run -e teensy41_meter -t upload` builds the firmware with `-D MANTRA_METER`. Once a second it prints over Serial how many cycles each `render()` takes (min, average, max, and as a percentage of the 2.9 ms block) and how much heap is free. The `?` serial command in the normal build also prints stats.

## Testing on host

```sh
make -C teensy/host test   # engine, effects and synth tests, with ASan + UBSan
make -C teensy/host run    # 440 Hz tone through ffplay
```

`host/engine_test.cpp` covers FIFO wraparound, tone and gain, stream buffering, drift correction (drop when full, repeat when low), rebuffering after an underrun, and the synth hook. To stream a file through the engine with a drifting producer clock:

```sh
teensy/host/build/teensy_sim --in song.wav --ppm 200 \
  | ffplay -f s16le -ar 44100 -ch_layout stereo -nodisp -
```
