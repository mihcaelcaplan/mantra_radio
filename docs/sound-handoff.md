# Sound handoff

How sound and control move through mantra radio, for whoever extends the synth's sound. Part 1 is the short tour. Part 2 is the reference for working in the code.

---

# Part 1: For humans

## The big picture

The Teensy 4.1 makes all the sound. It plays **one source at a time**: the FM synth, *or* Bluetooth audio from a phone (relayed by the ESP32), *or* a test tone. They are never mixed together. The effects (chorus, delay, reverb) belong to the synth, so Bluetooth music plays dry. That is by design.

```
  WHERE NOTES COME FROM                       WHERE MUSIC COMES FROM
  USB MIDI keyboard / DAW ──┐                 Phone ── Bluetooth ──> ESP32
  ESP32 over the bridge ────┤                                          │ SPI bridge
  Mac test window (sim) ────┘                                          ▼
            │                                               200 ms buffer (fifo)
            ▼                                                          │
   [ Arpeggiator ]  optional: turns held chords into patterns          │
            │                                                          │
            ▼                                                          │
   ┌─ FM SYNTH (DX7-style, up to 16 notes at once) ─────────┐          │
   │  per note: 6 operators, algorithm, feedback,           │          │
   │  brightness, envelope (ADSR), vibrato/tremolo LFO,     │          │
   │  glide, tuning                                         │          │
   │  all notes added together (mono)                       │          │
   │  then ONE low-pass filter (cutoff + resonance) + level │          │
   └────────────────────────────────────────────────────────┘          │
            │ mono                                                     │
            ▼                                                          │
   CHORUS ──> DELAY ──> REVERB      (stereo, true effects)             │
            │                                                          │
            ▼                                                          ▼
   ════════ ENGINE: picks ONE of  synth | stream | tone | silence ════════
                                   │
                              master volume
                                   │
                          headphone/line out (SGTL5000 codec)
```

## What each stage does

- **Arpeggiator**: plays held notes as a rhythmic pattern at the tempo.
- **FM synth**: the instrument. Each note is a little network of six sine oscillators ("operators") bending each other's pitch. *Algorithm* is the wiring, *feedback* adds grit, *brightness* turns the modulating operators up or down (duller or brighter), *ADSR* shapes each note's volume over time, *vibrato/tremolo* wobble pitch/volume, *glide* slides between notes.
- **Filter**: one low-pass on the *whole synth* after the notes are added up (not one per note, as on an analog polysynth). It darkens the sound; resonance adds a peak at the cutoff.
- **Chorus**: thickens and widens the mono synth into stereo.
- **Delay**: echoes, set either in seconds or in note lengths at the tempo (e.g. dotted eighth left, quarter right).
- **Reverb**: a room. One algorithm today (Freeverb style).
- **Engine**: switches between synth and Bluetooth, applies master volume.

What looks like an "effect" but is really part of the instrument: **filter, vibrato, tremolo, brightness, ADSR, glide**. They live inside the synth. Only **chorus, delay and reverb** are true after-the-fact effects.

## Where to tweak

| You want to change... | Look in |
|---|---|
| How chorus/delay/reverb sound, or add a new reverb | [teensy/lib/fx/src/effects.cpp](../teensy/lib/fx/src/effects.cpp) |
| Effect order, or where effects sit after the synth | [teensy/lib/synth/src/synth_source.cpp](../teensy/lib/synth/src/synth_source.cpp) (the end of `render()`) |
| Envelope, brightness, vibrato/tremolo, algorithm, MIDI CC mapping | [teensy/lib/synth/src/fm_synth.cpp](../teensy/lib/synth/src/fm_synth.cpp) |
| The filter itself | [teensy/lib/synth/src/dexed/PluginFx.cpp](../teensy/lib/synth/src/dexed/PluginFx.cpp) |
| Polyphony (notes at once) | [teensy/lib/synth/src/dexed/config.h](../teensy/lib/synth/src/dexed/config.h) (`MAX_NOTES`) |
| Sliders in the Mac test window | [teensy/host/synth_window.mm](../teensy/host/synth_window.mm) |

## How to listen

On a Mac, from the repo root:

```sh
make -C teensy/host live
```

A window opens with sliders for every setting. Play on the computer keyboard (`a w s e d f t g y h u j ...` = C upward; `z`/`x` octave; `c`/`v` velocity; space = all notes off) or plug in any MIDI keyboard. After editing code, close the window and run the same command again: it rebuilds.

Check nothing broke: `make -C teensy/host test` (takes under a minute).

On the real hardware (Teensy on USB): from `teensy/`, `pio run -e teensy41 -t upload`, then play it as a USB MIDI device. Details in [bring-up.md](bring-up.md).

---

# Part 2: For agents

All paths are relative to the repo root. Line numbers are as of this writing; re-check with `grep -n` before editing.

## 1. Constants

| Thing | Value | Where |
|---|---|---|
| Sample rate | 44100 Hz (fixed; A2DP sink accepts only 44.1k) | `Engine::kSampleRate` [engine.h:50](../teensy/lib/engine/engine.h#L50); [a2dp_sink.cpp:18](../esp32/src/a2dp_sink.cpp#L18) |
| Block | 128 stereo frames = 2.902 ms | `Engine::kBlock` [engine.h:51](../teensy/lib/engine/engine.h#L51); `static_assert` vs `AUDIO_BLOCK_SAMPLES` in [main.cpp](../teensy/src/main.cpp) |
| FM core sub-block | 64 samples (`_N_`, `LG_N = 6`); envelopes and the DX7 LFO update once per 64 samples (~689 Hz control rate) | [dexed/synth.h:32](../teensy/lib/synth/src/dexed/synth.h#L32) |
| Polyphony | 16 (`MAX_NOTES`) | [dexed/config.h:13](../teensy/lib/synth/src/dexed/config.h#L13) |
| MIDI queue | 256 events, SPSC | `SynthSource::Queue` [synth_source.h:37](../teensy/lib/synth/src/synth_source.h#L37) |
| Settings queue | 32 `Setting`s, SPSC | `SynthSource::SettingQueue` [synth_source.h:48](../teensy/lib/synth/src/synth_source.h#L48) |
| Stream fifo | 16384 frames (~371 ms), starts at 8820 (200 ms) | [engine.h:52-53](../teensy/lib/engine/engine.h#L52) |
| Max delay | 1.5 s (`SynthSource::kMaxDelaySeconds`) | [synth_source.h:52](../teensy/lib/synth/src/synth_source.h#L52) |
| Teensy Audio blocks | `AudioMemory(8)` | [main.cpp:185](../teensy/src/main.cpp#L185) |

## 2. The audio path, in call order

Everything below runs in the **audio context**, once per block: on the Teensy, the Audio library's `update()` (software interrupt driven by I2S DMA); on the Mac, the CoreAudio callback ([live.mm:67](../teensy/host/live.mm#L67), under `audioMutex`); in `teensy_sim`, a paced loop.

1. `AudioEngineNode::update()` [teensy/src/main.cpp:44](../teensy/src/main.cpp#L44) allocates two `audio_block_t`, calls `Engine::render(l->data, r->data)`, transmits to `AudioOutputI2S`.
2. `Engine::render()` [engine.cpp:28](../teensy/lib/engine/engine.cpp#L28):
   - handles a pending `flush()` (stream skip),
   - if the source isn't Synth, calls `synth_->idle()` (drains queues silently),
   - switches on `source_`: `renderTone`, `renderStream` (fifo pop with drift correction), or `synth_->render(l, r)`. **Exactly one source per block; no mixer.**
   - `applyGain()` [engine.cpp:139](../teensy/lib/engine/engine.cpp#L139): Q15 master trim on int16 (skipped at gain 1.0).
3. `SynthSource::render(int16_t* left, int16_t* right)` [synth_source.cpp:124](../teensy/lib/synth/src/synth_source.cpp#L124):
   1. If `idle()` ran since the last render: `chorus_.reset(); delay_.reset(); reverb_.reset();` (no stale tails after switching back from stream).
   2. `applyVoice()`: a posted DX7 voice (`synth.voice`) is loaded.
   3. Drain `settings_` → `apply(const Setting&)` [synth_source.cpp:46](../teensy/lib/synth/src/synth_source.cpp#L46).
   4. Drain `queue_` (MIDI) → `apply(const midi::Event&)` [synth_source.cpp:16](../teensy/lib/synth/src/synth_source.cpp#L16). **Settings always apply before notes in the same block.**
   5. If the arp is on: `arp_.advance(kBlock, bpm_, sampleRate_, ...)` emits note-ons/offs into the synth.
   6. `synth_.render(left, kBlock)`: **mono int16** into `left`.
   7. If chorus, delay and reverb are all inactive: copy left→right, return (no float conversion).
   8. Else int16 → float (`/32768`) into stack `float l[128], r[128]` (both = mono), then **`chorus_.process` → `delay_.process` → `reverb_.process`** [synth_source.cpp:146-148](../teensy/lib/synth/src/synth_source.cpp#L146), then saturating `toQ15` back to int16.
4. `FmSynth::render(int16_t* out, size_t n)` [fm_synth.cpp:369](../teensy/lib/synth/src/fm_synth.cpp#L369): if a setting dirtied the voice, `applySettings()` (rewrites `dx_->data`, then `doRefreshVoice()`); `Dexed::getSamples()`; `getNumNotesPlaying()` (this is also what frees silent voices; must run every block).
5. `Dexed::getSamples(uint16_t n, int16_t* buffer)` [dexed/dexed.cpp:113](../teensy/lib/synth/src/dexed/dexed.cpp#L113):
   - if `refreshVoice`: `Dx7Note::update()` on every live voice, `lfo.reset(data + 137)`.
   - per 64-sample sub-block: one `lfo.getsample()`/`getdelay()` (a **single global LFO** shared by all voices), then each live voice `Dx7Note::compute()` into an `int32` buffer (fixed point; pitch/levels are log2 Q24), each voice **saturated to 16-bit range individually** (`signed_saturate_rshift(x >> 4, 24, 9) / 32768.0`) and summed into `float sumbuf[128]`. No normalisation by voice count.
   - `fx.process(sumbuf, n)` → `PluginFx::process` [dexed/PluginFx.cpp:108](../teensy/lib/synth/src/dexed/PluginFx.cpp#L108): DC blocker, `Gain` (CC7 volume, 0..1.27), then the OB-Xd-style 4-pole low-pass (skipped when `Cutoff == 1.0`). This filter is on the **summed mono voice mix**, not per voice.
   - a "mild compression" loop that only tracks `vuSignal` (it does not compress anything; nothing reads `vuSignal`).
   - saturating float → int16.

### Data formats along the path

| Stage | Format |
|---|---|
| Inside `Dx7Note` / `FmOpKernel` | int32 fixed point, Q24 log-domain envelopes and pitch, sine tables |
| Voice sum, `PluginFx` | float, nominal ±1 (each voice pre-clipped to ±1) |
| `FmSynth::render` output | int16 mono (hard-saturated) |
| `fx::*::process` | float ±1, stereo, in place |
| Delay line storage | int16 (`Delay::buf_`), to save RAM; feedback is re-quantised every pass |
| Reverb / chorus storage | float |
| Engine, fifo, codec | int16 stereo (`Frame {int16_t l, r}`) |

So the synth output is quantised to int16 *before* the effects, and clipped twice (end of `getSamples`, end of `SynthSource::render`). Reverb wet is added at `kWetScale = 3.0` on top of full-level dry, and delay echo on top of full dry; there is no limiter. Stacking voices + CC7 > 1.0 + delay + reverb can hard-clip.

## 3. The control path

### Producers (main loop / control thread)

| Source | Code | Lands in |
|---|---|---|
| USB MIDI (board) | `loop()` reads `usbMIDI` [main.cpp:274](../teensy/src/main.cpp#L274) | `synth.post(midi::Event)` |
| Bridge `midi.event` (0x20) | `BridgeSlave::applyMidi` [bridge_slave.cpp:244](../teensy/lib/bridge_slave/src/bridge_slave.cpp#L244) | `synth_.post()` (all-or-nothing, Busy if no room) |
| Bridge `synth.param` (0x40) / `fx.param` (0x50) | `applyParam()` [bridge_slave.cpp:294](../teensy/lib/bridge_slave/src/bridge_slave.cpp#L294) | `SynthSource::set*()` → `settings_` |
| Bridge `synth.voice` (0x41) | `BridgeSlave::applyVoice` [bridge_slave.cpp:349](../teensy/lib/bridge_slave/src/bridge_slave.cpp#L349) | `SynthSource::postVoice()` (one in flight) |
| Bridge `engine.source/gain/tone` (0x30-0x32), `stream.control` | `applyEngine`, `applyStreamControl` | `Engine` setters under `AudioLock` |
| Serial keys `t f s 0 + -` | `loop()` [main.cpp](../teensy/src/main.cpp) | engine source; codec volume |
| Mac window (`teensy_live`) | `DirectBackend::setting` → `applyParam()` [live.mm:199](../teensy/host/live.mm#L199) | same as the bridge path |
| Mac CoreMIDI | CoreMIDI thread → `coreMidiQueue` → main thread `post()` [live.mm](../teensy/host/live.mm) | `synth->post()` |

The bridge dispatcher runs from `loop()` (`bridgeSlave.service()`), never from an interrupt, so USB MIDI and bridge MIDI share one producer thread. That is what makes the SPSC queue legal.

### Upstream of the bridge (ESP32 side)

`bridge::Master` [shared/bridge/src/bridge/master.h](../shared/bridge/src/bridge/master.h): `set(Setting)` from another task (HTTP server) through a 32-slot SPSC queue; `drainSettings()` coalesces by id into slots (`synth_[14]`, `fx_[6]`, `engine_[3]`, [master.h:150-158](../shared/bridge/src/bridge/master.h#L150)); `buildBatch()` [master.cpp](../shared/bridge/src/bridge/master.cpp) packs engine slots, then synth ids ascending, then fx ids ascending, then MIDI, into ≤256-byte reliable batches. After any re-handshake, every slot that was ever set is re-sent (`markAllPending`).

Text entry for settings: `bridge::text::parse()` [settings_text.h](../shared/bridge/src/bridge/settings_text.h) (table at lines 25-52), used by the ESP32's example `GET /set?param=reverb&v=0.7,0.3` ([esp32/src/bridge_task.cpp](../esp32/src/bridge_task.cpp)) and `esp32_sim --set reverb=0.7,0.3`. The ESP32 firmware has no MIDI source of its own today; MIDI over the bridge comes from `esp32_live` on the Mac.

### Wire format of a parameter

`msg::Param { uint8_t id; float v[4]; }`, 20 bytes on the wire (`u8 id, 3 reserved, f32 v[4]`), [protocol.h:225-251](../shared/bridge/src/bridge/protocol.h#L225). Unused `v[]` slots arrive as 0. `applyParam` rejects non-finite values.

### Parameter catalogue

| Name (text) | Wire | SynthSource setter | Ends up in | Category |
|---|---|---|---|---|
| adsr | synth 1 | `setAdsr(a,d,s,r)` | `FmSynth::applySettings`: carrier EG rates/levels in the patch | in-voice |
| clearadsr | synth 2 | `clearAdsr()` | back to the voice's EGs | in-voice |
| filter | synth 3 | `setFilter(hz, res)` | `dx_->fx.Cutoff/Reso` (PluginFx) | synth-global, post voice sum, pre-FX |
| brightness | synth 4 | `setBrightness(x)` | modulator output levels in the patch | in-voice |
| vibrato | synth 5 | `setVibrato(hz, depth)` | DX7 LFO speed/pitch depth bytes 137-143 | in-voice (global LFO) |
| tremolo | synth 6 | `setTremolo(hz, depth)` | DX7 LFO amp depth + carrier AMS | in-voice (shares LFO rate with vibrato; last call wins) |
| glide | synth 7 | `setGlide(s/oct)` | `Dexed::setPortamentoMode` | in-voice |
| mono | synth 8 | `setMono(on)` | `Dexed::setMonoMode` | voice allocation |
| tune | synth 9 | `setTune(semis)` | `controllers.masterTune` | in-voice |
| algorithm | synth 10 | `setAlgorithm(1..32 / -1)` | patch byte 134 | in-voice |
| feedback | synth 11 | `setFeedback(0..7 / -1)` | patch byte 135 | in-voice |
| arp | synth 12 | `setArp(on, mode, step, oct, gate)` | `Arpeggiator` (note routing) | pre-synth control |
| arplatch | synth 13 | `setArpLatch(on)` | `Arpeggiator` | pre-synth control |
| chorus | fx 1 | `setChorus(hz, depth)` | `fx::Chorus` | post-FX |
| delay | fx 2 | `setDelay(s, fb, level)` | `fx::Delay` | post-FX |
| delaysync | fx 3 | `setDelaySync(l16, r16, fb, level)` | `fx::Delay` via `syncDelay()` | post-FX |
| tempo | fx 4 | `setTempo(bpm)` | `bpm_`: delay sync **and** arp clock | global clock (filed under fx) |
| reverb | fx 5 | `setReverb(size, level)` | `fx::Reverb` | post-FX |
| source / gain / tone | engine 0x30-0x32 | `Engine` setters | engine | engine |

### MIDI CCs

Intercepted by `SynthSource::apply(midi::Event)` [synth_source.cpp:27-38](../teensy/lib/synth/src/synth_source.cpp#L27): 91 reverb level, 93 chorus depth, 94 delay level, 120/123 also clear the arp. Everything else goes to `FmSynth::controlChange` [fm_synth.cpp:142](../teensy/lib/synth/src/fm_synth.cpp#L142): 1 mod wheel (→ pitch mod, range 50), 2 breath, 4 foot, 7 volume (`PluginFx::Gain = v/100`, up to 1.27), 64 sustain, 71 resonance, 72 release, 73 attack, 75 decay (ADSR CCs: 1 ms..10 s exponential), 74 cutoff (20 Hz..20 kHz exponential; 127 = off), 120 panic, 121 reset controllers, 123 all notes off. Pitch bend ±2 semitones. Program change and poly pressure are ignored.

CCs bypass the `Master`'s slots: the ESP32 doesn't know about them, and a bridge re-handshake replays the last `fx.param`/`synth.param` values over them.

## 4. Threading rules and invariants

- **Audio context owns** `FmSynth`, `Dexed`, all `fx::*` objects, `Arpeggiator`, and the private state of `SynthSource`. Never call `FmSynth::*` or `fx::*::set` from the main loop; go through `SynthSource::set*()` (queue) or `post()`.
- **Each queue has exactly one producer.** If anything ever posts from an ISR or another thread, give it its own queue ([event_queue.h](../teensy/lib/midi/src/event_queue.h) header comment).
- `Engine` setters (`setSource`, `setGain`, tone) are plain fields: call them only inside `AudioNoInterrupts()` / `BridgePlatform::lockAudio()`. `Engine::flush()` and `fifo().push()` are lock-free (producer side).
- **No allocation, no blocking, no printing in the audio context.** Effects allocate in their constructors (`new (std::nothrow)`) when `SynthSource` is constructed (static init on the board, before `setup()`). On failure `ok()` is false, the effect passes audio through forever, and `effectsOk()` / `hello.caps & kCapFx` / `synth.status.effects_ok` say so.
- **Timing resolution is one block (2.9 ms).** Notes, settings and arp steps all land on block boundaries. There is no sample-accurate event timing.
- **Smoothing is per effect, not global:** `fx::Ramp` moves linearly over *one block* (chorus wet/width, delay mix, reverb feedback and mix); delay time glides with a ~50 ms one-pole; chorus rate jumps; filter cutoff/resonance **are not smoothed** (PluginFx recomputes coefficients when they change; CC74 sweeps can zipper). Voice-shaping settings (ADSR, brightness, vibrato, algorithm...) set `dirty_`, and the next `render()` (or the next note-on) rebuilds the patch and refreshes every live voice.
- **An effect is free when off:** `active()` is `ok() && !mix.silent()`; `SynthSource::render` skips the float round trip entirely if all three are inactive. Turning one on clears its buffers in that block (`Ramp::starting()`), as does switching back to the synth after `idle()`: up to ~383 KB of `memset` in one ISR block. The bring-up checklist has a row for measuring that spike.
- `idle()` (another source playing) applies settings, voices, note-offs and CCs, drops note-ons, and does not run the effects.
- `FmSynth::applySettings()` with ADSR on runs small brute-force searches (`riseRate`, `fallRate`, `egLevelFor`: 100 candidates each per carrier) in the audio interrupt. Cheap per call, but a slider drag re-runs it every block.

## 5. CPU and memory budget (Teensy 4.1, Cortex-M7 600 MHz, FPU single + double)

- **CPU:** budget per block is 2901 µs. Not yet measured on hardware: the [bring-up results table](bring-up.md#results) has the row empty. The pass bar there is max render < ~70 % of the block with a chord and all three effects on. Measure with `pio run -e teensy41_meter -t upload` (prints `meter:` min/avg/max µs and % per second) or `?` on serial (`AudioProcessorUsageMax`). Known per-sample costs: chorus does 2 `std::sin` per sample; reverb does 2×(8 combs + 4 allpasses); `PluginFx` uses some double-precision literals.
- **RAM2 (heap):** effect buffers ≈ 383 KB: chorus 16 KB (2×2048 floats), delay ≈ 265 KB (2×66152 int16 at 1.5 s), reverb ≈ 102 KB (25450 floats). [fx/README.md](../teensy/lib/fx/README.md) states 503,520 B heap and ~110 KB left after Dexed; that's from the linker, not a board reading. `?` and the boot line print real free heap. The fx README lists ways to free RAM (shorter max delay: 17.6 KB per 0.1 s; int16 reverb: ~51 KB; PSRAM `EXTMEM` if fitted; static buffers in RAM1, ~300 KB free, passed in from `main.cpp` so `lib/fx` stays hardware-free).
- **ISR stack per block:** `float l[128], r[128]` (1 KB) in `SynthSource::render`, `float sumbuf[128]` in `getSamples`, `Frame frames[128]` in `renderStream`.

## 6. Recipes

### Add a new post-processing effect (e.g. another reverb, a filter, an LFO'd auto-pan)

1. **DSP**: [teensy/lib/fx/src/effects.h](../teensy/lib/fx/src/effects.h) / [effects.cpp](../teensy/lib/fx/src/effects.cpp). Follow the existing shape: constructor takes `sampleRate` and allocates with `new (std::nothrow)`; `ok()`, `active()`, `set(...)` (clamp everything), `reset()`, `process(float* l, float* r, size_t n)` in place; use `fx::Ramp` for anything a user can move; `flush()` denormals in feedback paths; clear buffers when `Ramp::starting()`. Keep `lib/fx` free of Arduino/Teensy includes so it builds on host.
2. **Wiring**: [synth_source.h](../teensy/lib/synth/src/synth_source.h): member, constructor init list, a `Setting::Kind` value, a main-loop setter that calls `set(Kind, ...)` (max 4 floats), add it to `effectsOk()`. [synth_source.cpp](../teensy/lib/synth/src/synth_source.cpp): a `case` in `apply(const Setting&)`, insert its `process()` in the chain in `render()`, add it to the "all inactive" shortcut condition and to the post-idle `reset()` block. Optionally a CC in `apply(const midi::Event&)`.
3. **Wire protocol** (only if it's remote-controllable): new id in `FxParamId` [protocol.h:260](../shared/bridge/src/bridge/protocol.h#L260); **bump `kFxSlots`** in [master.h:151](../shared/bridge/src/bridge/master.h#L151) (`kSynthSlots` for a synth id), or `Master::set()` silently returns false for the new id; a `case` in `applyParam()` [bridge_slave.cpp:322](../teensy/lib/bridge_slave/src/bridge_slave.cpp#L322); a row in `bridge::text::table()` [settings_text.h](../shared/bridge/src/bridge/settings_text.h) (`args` must match exactly what the parser should accept); the id table in [docs/bridge/messages.md](bridge/messages.md).
4. **Mac window**: [synth_window.mm](../teensy/host/synth_window.mm): fields in `struct Sound`, a `Group` value (before `kGroups`), a `case` in `push()`, and rows in the controls table (~lines 178-225).
5. **Docs**: [teensy/lib/fx/README.md](../teensy/lib/fx/README.md) (memory line), [teensy/lib/synth/README.md](../teensy/lib/synth/README.md) effects table.
6. **Tests**: [teensy/host/fx_test.cpp](../teensy/host/fx_test.cpp) (behaviour, off-is-transparent, allocation failure), [synth_test.cpp](../teensy/host/synth_test.cpp) (`testEffectsInSource`, `testNoStaleTailsAfterIdle`), [bridge_slave_test.cpp](../teensy/host/bridge_slave_test.cpp), [shared/bridge/test/master_test.cpp](../shared/bridge/test/master_test.cpp) (text parse + coalescing).

To offer several reverb algorithms behind the existing `reverb` id, `v[2]`/`v[3]` of `kFxReverb` are unused today and arrive as 0 from every current sender, so 0 can keep meaning Freeverb. The text table's `args` for `reverb` (2) would need to change for `/set` to pass a third value.

### Add a synth (in-voice) parameter

`FmSynth` setter in [fm_synth.h](../teensy/lib/synth/src/fm_synth.h)/[.cpp](../teensy/lib/synth/src/fm_synth.cpp). If it's expressible as DX7 patch bytes, store it in a member, call `rebuildVoice()`, and apply it in `applySettings()` on top of `patch_` (so it survives `loadVoice()`). If it needs per-sample DSP inside voices, it goes into `dexed/` (`Dx7Note::compute`, `FmOpKernel`); mark changes `mantra radio:` and add them to the "Changes from upstream" list in [synth/README.md](../teensy/lib/synth/README.md) (GPL modification record). Then the same `Setting::Kind` / `kSynthParam` / `kSynthSlots` / `applyParam` / text table / window steps as above.

### Moving things between "voice" and "post" stages

- The filter is in `Dexed::getSamples` → `PluginFx`, on the mono voice sum. A per-voice filter would need to live in `Dx7Note` (after `compute`, before the sum). A post-FX stereo filter would be a new `fx::` class in the chain.
- Vibrato/tremolo use the single DX7 LFO (99 quantised speeds, sine/tri/saw/square/S&H, stepped at 689 Hz). Free-running LFOs for effect parameters don't exist yet; the only other LFO is inside `fx::Chorus`.
- The int16 hop between `FmSynth::render` and the FX chain is in `SynthSource::render`; removing it means giving `FmSynth`/`Dexed::getSamples` a float output path.

## 7. Running and listening

| Goal | Command | Notes |
|---|---|---|
| Play the synth live (macOS) | `make -C teensy/host live` | Window + computer keyboard + any CoreMIDI device. Settings go through `applyParam()`, the dispatcher's own translation. `--volume 0.3` on `build/teensy_live`. |
| Same, over the real bridge protocol | `make -C esp32/host live` | Runs `teensy_live --bridge` and `esp32_live` (window feeds `bridge::Master`). |
| Unit tests (ASan + UBSan) | `make -C teensy/host test` | engine, fx, synth, arp, bridge_slave; prints measured numbers (filter dB, echo times, zero crossings). |
| Bridge core tests | `make -C shared/bridge test` | Master coalescing, text parser. |
| Tone / stream through ffplay | `make -C teensy/host run`; `./build/teensy_sim --in song.wav \| ffplay -f s16le -ar 44100 -ch_layout stereo -nodisp -` | `teensy_sim` has no MIDI input; it can't play synth notes on its own (and `esp32_sim` sends settings via `--set`, not notes). Off macOS, render the synth from a test-style harness instead. |
| Flash Teensy | from `teensy/`: `pio run -e teensy41 -t upload`; `pio device monitor -e teensy41` | Shows up as USB Serial + MIDI + Audio. Serial: `f` synth, `t` tone, `s` stream, `0` silence, `+`/`-` codec volume, `?` stats. |
| CPU / heap on hardware | `pio run -e teensy41_meter -t upload` | One `meter:` line per second. |
| Remote settings on hardware | `http://192.168.4.1/set?param=reverb&v=0.7,0.3` | ESP32 example endpoint; `GET /set` lists names. |

See [host-simulation.md](host-simulation.md) and [bring-up.md](bring-up.md) for the full procedures.

## 8. Gotchas and known inconsistencies

- **Settings re-send in id order, not in the order they were set.** `Master::buildBatch` walks slots by ascending id, and every slot ever set is replayed after a handshake. Pairs that overwrite each other's state can come out wrong: `adsr` (1) / `clearadsr` (2): set adsr after clearadsr, and a replay ends with the voice's own envelopes; `delay` (2) / `delaysync` (3): a replay always ends synced if both were ever set; `vibrato` (5) / `tremolo` (6) both carry the shared LFO rate, so tremolo's rate wins. The same ordering applies if both are pending in one batch. The Mac window sends one or the other from a single group, so it mostly hides this.
- **CC changes aren't known to the ESP32** and get overwritten by a bridge replay (see §3).
- **Tempo lives in `fx.param`** but also clocks the arpeggiator.
- **The "mild compression" comment in `Dexed::getSamples`** is upstream's; the loop only tracks a peak level nobody reads.
- **No headroom management**: per-voice clip, float sum of up to 16 voices, clip to int16, then FX add wet on top of full dry and clip again. CC7 allows gain up to 1.27.
- **Filter range mismatch**: CC74 maps to 20 Hz..20 kHz, but `PluginFx` floors at 60 Hz and treats ≥19 kHz as off.
- **Stream and synth never sound together**; `stream.control start` switches the engine to Stream and `stop` restores the previous source. Effects are synth-only by design.
