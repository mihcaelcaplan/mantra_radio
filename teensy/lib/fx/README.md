# fx

Stereo effects in plain C++, used by `SynthSource` after the synth. They don't apply to the Bluetooth stream, which plays as it comes in.

- `fx::Chorus::set(rateHz, depth)`: two modulated delays, one per side. Turns mono into stereo.
- `fx::Delay::set(seconds, feedback, mix)` or `set(leftSeconds, rightSeconds, feedback, mix)`: echo, laid out like Ableton's Simple Delay. Time changes glide.
- `fx::Reverb::set(size, mix)`: Freeverb-style room (8 combs into 4 allpasses per side).

Each works in place on float blocks: `process(float* l, float* r, size_t n)`. Each is off at level 0 and costs nothing then. Levels ramp over a block, and buffers are cleared when an effect turns back on. `process()` never allocates. `SynthSource` has the main-loop setters: `setChorus`, `setDelay`, `setDelaySync`, `setTempo`, `setReverb`.

## Memory and headroom

The buffers are allocated on the heap (RAM2 on the Teensy) when `SynthSource` is constructed: chorus 16 KB, delay 265 KB (1.5 s, stereo, already stored as int16), reverb 102 KB, about 383 KB in all. The link reports 503,520 B free for the heap, so roughly 110 KB is left once Dexed's own allocations are made; `?` and the `teensy41_meter` build print the real figure.

If an allocation fails, that effect reports `ok() == false` and stays off: `set()` is accepted and `process()` passes audio through, so nothing crashes later. The synth still plays. `main.cpp` prints `ERROR: effects off …` once USB serial is up, and `?` says so too.

If RAM2 gets tight once the bridge buffers land, in order of ease:

- A shorter maximum delay (`SynthSource::kMaxDelaySeconds`) saves 17.6 KB per 0.1 s.
- Store the reverb as int16, at the cost of a little noise in long tails: saves about 51 KB.
- Use one mono delay line with a left and a right tap: about 130 KB at 1.5 s. The delay would then run before the chorus, and the two sides would share one feedback path.
- Move the delay line to PSRAM (`EXTMEM` / `extmem_malloc()`) if a chip is fitted on the Teensy 4.1. It's slower than RAM2 but cached, and fine for a line read in order. The delay would need to take its buffer or an allocator from `main.cpp`, so `lib/fx` stays free of Teensy code.
- RAM1 has about 300 KB free, shared with the stack. A static buffer there is the fastest option, but it would have to come from `main.cpp` for the same reason.
