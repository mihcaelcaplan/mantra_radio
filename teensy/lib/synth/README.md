# synth

The MicroDexed DX7 FM engine as plain C++, driven by `midi::Event`s.

- `src/fm_synth.*`: `FmSynth`, a small API over MicroDexed's `Dexed` class (notes, CCs, pitch bend, voice loading, volume).
- `src/synth_source.*`: `SynthSource`, the engine's `Source::Synth` (`BlockRenderer`). It owns the synth and two lock-free queues, for MIDI events and sound settings. The main loop calls `post()` and the setters below; the audio interrupt drains both queues, then renders one block.
- `src/dexed/`: the FM core from [MicroDexed](https://codeberg.org/dcoredump/MicroDexed) at commit `c30955409ad9`, which is based on [Dexed](https://github.com/asb2m10/dexed) and Google's music-synthesizer-for-android.

## Sound settings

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

Times are approximate: they're mapped to the DX7's 100 rate steps, about 20% apart. Decay and release count down to -60 dB. MIDI CCs: 73 attack, 75 decay, 72 release, 74 cutoff, 71 resonance.

## Licence

`src/dexed/` is GPL-3.0-or-later (MicroDexed, Dexed) and Apache-2.0 (the Google files). See the licence files there. Anything linked with it, including the Teensy firmware, is distributed under GPL-3.0.

## Changes from upstream

Every change is marked `mantra radio:` in the source.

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
- `Dexed::getSamples`: the `float sumbuf[n_samples]` VLA on the ISR stack is now a fixed `AUDIO_BLOCK_SAMPLES` array; larger requests are clamped.
