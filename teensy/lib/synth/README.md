# synth

The MicroDexed DX7 FM engine as plain C++, driven by `midi::Event`s.

- `src/fm_synth.*`: `FmSynth`, a small API over MicroDexed's `Dexed` class (notes, CCs, pitch bend, voice loading, volume).
- `src/synth_source.*`: `SynthSource`, the engine's `Source::Synth` (`BlockRenderer`). It owns the synth and a lock-free MIDI event queue. The main loop calls `post()`; the audio interrupt drains the queue, then renders one block.
- `src/dexed/`: the FM core from [MicroDexed](https://codeberg.org/dcoredump/MicroDexed) at commit `c30955409ad9`, which is based on [Dexed](https://github.com/asb2m10/dexed) and Google's music-synthesizer-for-android.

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
- `Dexed::getSamples`: the `float sumbuf[n_samples]` VLA on the ISR stack is now a fixed `AUDIO_BLOCK_SAMPLES` array; larger requests are clamped.
