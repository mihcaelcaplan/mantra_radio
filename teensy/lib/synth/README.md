# synth

The MicroDexed DX7 FM engine as plain C++, driven by `midi::Event`s, with sound settings on top of the loaded voice and stereo effects after it. `SynthSource` is what the engine plays as `Source::Synth`.

## How it fits

```
 main loop:  post(midi::Event), setAdsr(), setReverb(), ...
                 │ EventQueue<256>       │ SettingQueue<32>
                 ▼                       ▼
 audio interrupt:  SynthSource::render() ──▶ FmSynth (mono) ──▶ fx: chorus, delay, reverb (stereo) ──▶ Engine
```

- `src/fm_synth.*`: `FmSynth`, a small API over MicroDexed's `Dexed` class (notes, CCs, pitch bend, voice loading, volume).
- `src/synth_source.*`: `SynthSource`, the engine's `Source::Synth` (`BlockRenderer`). It owns the synth, the effects (`lib/fx`: chorus, delay, reverb, run in stereo after the synth) and two lock-free queues, for MIDI events and settings. The main loop calls `post()` and the setters below; the audio interrupt drains both queues, then renders one block.
- `src/dexed/`: the FM core from [MicroDexed](https://codeberg.org/dcoredump/MicroDexed) at commit `c30955409ad9`, which is based on [Dexed](https://github.com/asb2m10/dexed) and Google's music-synthesizer-for-android.

Related: [engine](../engine/README.md) (plays it), [midi](../midi/README.md) (events and queues), [fx](../fx/README.md) (effects and their memory). The bridge reaches the setters through typed `synth.param` and `fx.param` messages ([bridge messages](../../../docs/bridge/messages.md)).

## Quick usage

```cpp
static SynthSource synth;              // allocates the effect buffers: construct at startup
engine.setSynth(&synth);

// main loop
synth.post(midi::Event::noteOn(0, 60, 100));
synth.setAdsr(0.01f, 0.3f, 0.6f, 0.8f);
synth.setReverb(0.7f, 0.3f);
```

## Key API

- `SynthSource::post(event)`: MIDI in, main loop. False if the queue is full.
- `SynthSource::set*()`: sound settings and effects, main loop. False if the settings queue is full.
- `SynthSource::setChannel(ch)`: listen on one channel, or `kOmni`.
- `FmSynth::loadVoice()` / `loadPackedVoice()`: DX7 voice data, audio context only.

The full settings and effects tables are under Details.

## Details

### Sound settings

One call each, from the main loop (`SynthSource`) or the audio context (`FmSynth`). They sit on top of the loaded voice, survive `loadVoice()`, and reach notes that are already playing.

| Call | Does |
|------|------|
| `setAdsr(attack, decay, sustain, release)` | Amplitude envelope on the carrier operators. Seconds, seconds, level 0..1, seconds. The modulators keep the voice's envelopes. `clearAdsr()` goes back to the voice's. |
| `setFilter(cutoffHz, resonance)` | 24 dB/octave low-pass (Dexed's `PluginFx`). 19 kHz and above is off. |
| `setBrightness(amount)` | Scales modulator levels: 0 = pure sine carriers, 0.5 = as programmed, 1 = full. |
| `setVibrato(rateHz, depth)` | LFO to pitch. Depth 1 is about ±1.5 semitones. |
| `setTremolo(rateHz, depth)` | LFO to carrier level. Shares the LFO (and its rate) with vibrato. |
| `setGlide(secondsPerOctave)` | Portamento. 0 = off. |
| `setMono(on)` | One voice, legato. |
| `setTune(semitones)` | Pitch offset, fractions allowed. |
| `setAlgorithm(1..32)` | DX7 operator routing. -1 = the voice's own. |
| `setFeedback(0..7)` | Operator feedback. -1 = the voice's own. |

Times are approximate: they're mapped to the DX7's 100 rate steps, about 20% apart. Decay and release count down to -60 dB.

### Effects

Effects (`SynthSource` only), in this order after the synth. Each is off at level 0 and costs nothing when off.

| Call | Does |
|------|------|
| `setChorus(rateHz, depth)` | Two modulated delays, one per side: widens the mono synth into stereo. |
| `setDelay(seconds, feedback, level)` | Echo, up to 1.5 s. Time changes glide (the pitch bends, like Ableton's Repitch). |
| `setDelaySync(left16ths, right16ths, feedback, level)` | Ableton Simple Delay layout: a time per side in 16th notes at the tempo. `setDelaySync(3, 4, …)` = dotted eighth left, quarter right. |
| `setTempo(bpm)` | Tempo for `setDelaySync` and the arpeggiator; synced times follow it. |
| `setReverb(size, level)` | Freeverb-style room; size 0..1 sets the decay (about 0.5 s to 2 s and beyond). |

The effect buffers and what to do if RAM gets tight are in [fx](../fx/README.md).

### Arpeggiator

`setArp(on, mode, step, octaves, gate)` and `setArpLatch(on)`. While it's on, note-ons and note-offs go to the arpeggiator ([lib/midi](../midi/README.md)) instead of the synth, and it plays the held notes at `setTempo`'s bpm, on block boundaries (~2.9 ms).

| Argument | |
|------|------|
| `mode` | `Arpeggiator::Mode::Up`, `Down`, `UpDown`, `Random` or `Played` (the order the keys went down) |
| `step` | One step in 16th notes: 0.5 = 32nds, 1 = 16ths, 2 = 8ths, 4/3 = 8th triplets |
| `octaves` | 1..4: the pattern repeats this many octaves up |
| `gate` | 0.05..1: the share of a step each note sounds |

Turning it on or off releases whatever is sounding, so keys held across the switch need pressing again. CC 123 (all notes off) clears it. Over the bridge it is `synth.param` 12 (`setArp`) and 13 (`setArpLatch`).

### MIDI CCs

73 attack, 75 decay, 72 release, 74 cutoff, 71 resonance, 91 reverb level, 93 chorus depth, 94 delay level.

### Testing on host

`make -C teensy/host test` runs `host/synth_test.cpp` and `host/arp_test.cpp` (and the engine and effects tests) with ASan and UBSan.

### Licence

`src/dexed/` is GPL-3.0-or-later (MicroDexed, Dexed) and Apache-2.0 (the Google files). See the licence files there. Anything linked with it, including the Teensy firmware, is distributed under GPL-3.0.

### Changes from upstream

Every change is marked `mantra radio:` in the source. This list is the modification record for the GPL port: keep it complete and itemised.

- `config.h` is replaced by a slim version: no Arduino or Teensy Audio dependency. It includes a portable `signed_saturate_rshift` and `constrain`.
- Removed `#include <Arduino.h>` / `<Audio.h>`, the `extern` globals from the MicroDexed sketch, and `OSAtomic` (deprecated on macOS).
- `millis()` for voice stealing is replaced by a key counter. `min_timer` now starts at `UINT32_MAX`; upstream used `0xffff`, which stopped picking the oldest voice after 65 s.
- `arm_float_to_q15` is replaced by a saturating loop. `abs` on float is replaced by `fabsf`.
- Bug fixes for state read before it was set (found with ASan/UBSan on host):
  - `Dexed::engineType`: a garbage 0 made `setEngineType(MODERN)` return before setting `controllers.core`, causing a null-pointer crash on the first note.
  - `Dexed::monoMode`, `refreshMode`, `refreshVoice`, `sustain`.
  - `Dx7Note::fb_buf_`: feedback state for the first note.
- `EngineMkI.cpp`: `min<int>(...)`, because `int32_t` is `long` on ARM.
- Built with `-fwrapv`: the phase accumulators rely on signed wraparound.
- `controllers.h`: range/assign clamps used `r < 0 && r > 99`, which is always false, so out-of-range values passed through. Now `r > 99`.
- `Env::update` (voice edits on playing notes) re-aims the stage each note is in. Upstream sent every held note to stage 3, which cut attacks short, and left releasing notes on their old rate.
- `Dexed::keydown`: the voice-stealing timestamp was written to `voices[i]` (the loop counter) instead of the slot used, so stealing took the wrong voice and could leave a note stuck.
- `ProcessorVoice::porta` was never set but is passed to `Dx7Note::update` on every voice refresh. Now set on keydown (-1 initially). `Dx7Note::update` no longer snaps a gliding note to its target.
- `FmCore::get_carrier_operators` counted modulators that add into a bus as carriers (`ops & OUT_BUS_ADD`); now `(ops & 7) == OUT_BUS_ADD`, as `n_out()` does. It decides when a voice is silent and can be freed.
- `Dexed::getNumNotesPlaying` is also where silent voices are freed. MicroDexed polled it from `loop()`; `FmSynth::render` now calls it every block, or voices are never freed.
- `Dexed::getSamples`: the `float sumbuf[n_samples]` VLA on the ISR stack is now a fixed `AUDIO_BLOCK_SAMPLES` array; larger requests are clamped.
