# fx

Stereo effects in plain C++: chorus, delay and reverb, working in place on float blocks. `SynthSource` runs them after the synth. They don't apply to the Bluetooth stream, which plays as it comes in.

## How it fits

```
 FmSynth (mono int16) ──▶ float stereo ──▶ Chorus ──▶ Delay ──▶ Reverb ──▶ int16 ──▶ Engine
                          (all inside SynthSource::render, in the audio interrupt)
```

The main-loop setters live on `SynthSource` in [lib/synth](../synth/README.md): `setChorus`, `setDelay`, `setDelaySync`, `setTempo`, `setReverb`. They reach the effects through its settings queue. `Engine` has no effects stage, by design ([engine](../engine/README.md)).

## Quick usage

```cpp
fx::Reverb reverb(44100.0f);           // allocates: construct at startup
reverb.set(0.7f, 0.3f);                // size, level
reverb.process(left, right, 128);      // floats -1..1, in place, audio context
```

## Key API

- `fx::Chorus::set(rateHz, depth)`: two modulated delays, one per side. Turns mono into stereo.
- `fx::Delay::set(seconds, feedback, mix)` or `set(leftSeconds, rightSeconds, feedback, mix)`: echo, laid out like Ableton's Simple Delay. Time changes glide.
- `fx::Reverb::set(size, mix)`: Freeverb-style room (8 combs into 4 allpasses per side).
- `process(float* l, float* r, size_t n)` on each, and `ok()`: false if its buffers failed to allocate.

## Details

### Behaviour

Each works in place on float blocks: `process(float* l, float* r, size_t n)`. Each is off at level 0 and costs nothing then. Levels ramp over a block, and buffers are cleared when an effect turns back on. `reset()` clears them on demand: `SynthSource` calls it when the synth is selected again after another source, so a tail frozen while the synth was idle never plays out. `process()` never allocates.

### Memory and headroom

The buffers are allocated on the heap (RAM2 on the Teensy) when `SynthSource` is constructed: chorus 16 KB, delay 265 KB (1.5 s, stereo, already stored as int16), reverb 102 KB, about 383 KB in all. The link reports 503,520 B free for the heap, so roughly 110 KB is left once Dexed's own allocations are made; `?` and the `teensy41_meter` build print the real figure.

If an allocation fails, that effect reports `ok() == false` and stays off: `set()` is accepted and `process()` passes audio through, so nothing crashes later. The synth still plays. `main.cpp` prints `ERROR: effects off …` once USB serial is up, and `?` says so too.

The bridge's own buffers are listed in [Teensy dispatcher and RAM](../../../docs/bridge/teensy-dispatcher.md): about 2 KB of RAM2.

If RAM2 gets tight once the bridge buffers land, in order of ease:

- A shorter maximum delay (`SynthSource::kMaxDelaySeconds`) saves 17.6 KB per 0.1 s.
- Store the reverb as int16, at the cost of a little noise in long tails: saves about 51 KB.
- Use one mono delay line with a left and a right tap: about 130 KB at 1.5 s. The delay would then run before the chorus, and the two sides would share one feedback path.
- Move the delay line to PSRAM (`EXTMEM` / `extmem_malloc()`) if a chip is fitted on the Teensy 4.1. It's slower than RAM2 but cached, and fine for a line read in order. The delay would need to take its buffer or an allocator from `main.cpp`, so `lib/fx` stays free of Teensy code.
- RAM1 has about 300 KB free, shared with the stack. A static buffer there is the fastest option, but it would have to come from `main.cpp` for the same reason.

### Testing on host

`make -C teensy/host test` runs `host/fx_test.cpp`: delay echo times, reverb decay by size, and chorus stereo spread, with ASan and UBSan.
