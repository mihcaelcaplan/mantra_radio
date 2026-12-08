# Bridge: messages

The full message catalogue: types, directions, classes, body layouts and what each one calls on the Teensy. Part of the [bridge spec](../bridge.md). The container every message sits in is in [Framing](framing.md#messages-in-the-payload).

## Catalogue

The type ids and body codecs are in code in [`shared/bridge/src/bridge/protocol.h`](../../shared/bridge/src/bridge/protocol.h) (`bridge::msg`).

Direction: M = ESP32 → Teensy, S = Teensy → ESP32. Class R = reliable (part of a batch, see [Reliable delivery](reliability.md)), U = unreliable (latest wins or loss is acceptable).

| Type | Name | Dir | Class | Body | Maps to |
|---|---|---|---|---|---|
| `0x01` | `link.hello` | M, S | U | `u16 version_minor, u16 max_payload, u32 caps, char build[16]` (24 B) | Handshake, see [Errors](errors.md). `caps` bit 0 stream, bit 1 synth, bit 2 fx, bit 3 firmware update (since minor version 2). |
| `0x02` | `link.error` | M, S | R (code 1: U) | `u8 code, u8 detail, u16 rseq` (4 B) | See error codes below. Code 1 (version mismatch) is sent outside batches, before or instead of a handshake, and receivers must accept `link.error` 1 outside batches even though `link.error` is otherwise R (in code, `msg::isReliable()` returns true for the type, so the receiver checks the code). |
| `0x03` | `link.log` | S | U | UTF-8 text, max 200 bytes | Teensy diagnostics, for the ESP32's web UI. |
| `0x04` | `link.test` | M, S | U | `u32 counter, u32 reserved`, then a PRBS fill (xorshift32 seeded from the counter) to the end of the payload | Bench bring-up only (`esp32dev_linktest`). The slave enters test mode on the first one and replies with `link.test_report` plus its own full-width `link.test`; a `link.hello` ends test mode. See [Bring-up](../bring-up.md#step-3-link-test). |
| `0x05` | `link.test_report` | S | U | `u32 ok, crc, pattern, missed, dup, last` (24 B) | The slave's cumulative receive counters for `link.test`. |
| `0x10` | `audio.frames` | M | U | `u16 count, u16 reserved, s16 L/R × count` | `engine.fifo().push(frames, count)`. 44.1 kHz stereo. Max **249** frames (4 + 4 + 996 = 1004 bytes). Never retransmitted. |
| `0x11` | `stream.control` | M | R | `u8 op` (0 start, 1 stop, 2 flush) | Start: the dispatcher saves the current source, then `setSource(Stream)`. Stop: it restores the saved source; `Engine` keeps no previous source itself. Flush empties the fifo, for track skip or pause: `Engine::flush()`, done by the audio context at its next block (see [Open questions](open-questions.md#closed) for a known issue). |
| `0x20` | `midi.event` | M | R | `u8 count`, 3 reserved bytes, then `count` × `{u8 type, u8 channel, u8 data1, u8 data2}` | One `midi::Event` each, with `source = Source::Bridge`, then `synth.post(e)`. `type` is the `midi::Type` status nibble (0x80..0xE0), `channel` 0..15. Max 249 events (4 + 4 + 996 = 1004 bytes). All or nothing (see Busy). While the engine's source isn't Synth, `SynthSource::idle()` drops note-ons (note-offs and controllers still apply), so notes sent then don't sound when the source switches back. |
| `0x30` | `engine.source` | M | R | `u8 source`: **0 Silence, 1 Tone, 2 Synth, 3 Stream**. 4 or more gets `link.error` 2. | `Engine::setSource()`. The wire values are fixed here, independent of the C++ enum order. |
| `0x31` | `engine.gain` | M | R | `f32 gain` 0..1 | `Engine::setGain()`. |
| `0x32` | `engine.tone` | M | R | `f32 hz, f32 amplitude` | `setToneFrequency()`, `setToneAmplitude()`. Bring-up only. |
| `0x40` | `synth.param` | M | R | `u8 id, u8 reserved[3], f32 v[4]` (20 B) | One `SynthSource` setter, ids below. |
| `0x41` | `synth.voice` | M | R | `u8 format, u8 reserved[3], data` | Format 0: 155-byte VCED (`FmSynth::loadVoice`). Format 1: 128-byte packed bulk-dump entry (`loadPackedVoice`). Goes through `SynthSource::postVoice()`, a one-voice mailbox applied at the next block; Busy (`link.error` 3) while the previous voice is still pending. |
| `0x50` | `fx.param` | M | R | `u8 id, u8 reserved[3], f32 v[4]` (20 B) | One `SynthSource` effect setter, ids below. |
| `0x60` | `engine.stats` | S | U | see below (24 B) | `Engine::stats()`, `fifo().size()`, `buffering()`. Every 100 ms, and in the reply after `status.request`. |
| `0x61` | `synth.status` | S | U | `u8 notes_playing, u8 effects_ok, u8 reserved[2], u32 midi_dropped, u32 settings_dropped` (12 B) | `FmSynth::notesPlaying()`, `SynthSource::effectsOk()` (0 = the effect buffers failed to allocate, so `fx.param` does nothing), `queue().dropped()`, `settings().dropped()`, full 32-bit. Sent with `engine.stats`. |
| `0x62` | `status.request` | M | U | empty | Ask for `engine.stats` + `synth.status` now. |
| `0x80` | `fw.begin` | M | R | `u32 size, u32 crc32` (8 B) | Starts a [firmware update](#teensy-firmware-update): silences the engine, resets the receive state. Since minor version 2. |
| `0x81` | `fw.data` | M | R | `u32 offset`, then up to 512 image bytes | Written to the update buffer, sectors erased as reached. Offsets in order, no gaps. |
| `0x82` | `fw.commit` | M | R | empty | Checks size, CRC and image, then installs and reboots. |
| `0x83` | `fw.status` | S | U | `u8 state, u8 error, u16 reserved, u32 written, u32 size` (12 B) | In every reply while an update is on. State 0 idle, 1 receiving, 2 installing, 3 failed; errors in `protocol.h` (`msg::FwError`). |

**Reserved: `0x70`–`0x7F`, host sims only, never on the real link.** `0x70` is `sim.clock` (M, U): 8 bytes, u64 samples at 44.1 kHz, little-endian, the master's virtual time, so the peer's simulated I2S clock follows it (`esp32_sim --virtual`).

## Teensy firmware update

The ESP32 can flash the Teensy: open `http://192.168.4.1/update` on its AP and drop `teensy/.pio/build/teensy41/firmware.hex`. If it goes wrong, flash over USB as usual.

1. **Browser:** turns the `.hex` into the raw flash image (from `0x60000000`) and checks it carries the updater id (`msg::kFwImageId`). Firmware without it couldn't be updated this way again.
2. **ESP32** (`esp32/src/teensy_update.cpp`): saves the image to the `storage` partition (960 KB), with its CRC. The bridge task then calls `Master::startFirmware()`, which needs the Teensy's `caps` bit 3.
3. **Bridge:** `fw.begin`, then one 512-byte `fw.data` per reliable batch, then `fw.commit`. Settings and MIDI wait meanwhile, and a link reset fails the update.
4. **Teensy** (`teensy/src/fw_flash.cpp`):
   - Writes into a 3 MB buffer at `0x60400000`. Each 4 KB sector erase stops interrupts for tens of ms, so audio is silenced and READY waits; the master just retries.
   - On `fw.commit`, checks CRC32, the Teensy 4 boot header and the id. Then it copies the buffer over the program from RAM with every interrupt off, and resets.
5. **Done:** the ESP32 counts the next handshake as success, or fails after 60 s. `/update/status` reports each step; the page polls it.

A power cut during the copy (about 1–2 s) leaves a Teensy that needs USB and the Program button.

## `synth.param` and `fx.param` ids

These ids are stable wire values, not the `SynthSource::Setting::Kind` enum, so the enum can change freely. Unused `v` entries are 0. Each id calls the `SynthSource` setter of the same name. The setters are main-loop safe, and each returns false when its 32-entry settings queue is full.

| Msg | Id | Setter | v[0..3] |
|---|---|---|---|
| synth | 1 | `setAdsr` | attack s, decay s, sustain 0..1, release s |
| synth | 2 | `clearAdsr` | none |
| synth | 3 | `setFilter` | cutoff Hz (19 kHz and above = off), resonance 0..1 |
| synth | 4 | `setBrightness` | 0..1, 0.5 = as programmed |
| synth | 5 | `setVibrato` | rate Hz, depth 0..1 (one LFO rate, shared with tremolo) |
| synth | 6 | `setTremolo` | rate Hz, depth 0..1 |
| synth | 7 | `setGlide` | seconds per octave, 0 = off |
| synth | 8 | `setMono` | 0 or 1 |
| synth | 9 | `setTune` | semitones |
| synth | 10 | `setAlgorithm` | 1..32, −1 = the voice's own |
| synth | 11 | `setFeedback` | 0..7, −1 = the voice's own |
| synth | 12 | `setArp` | mode (−1 = off, 0 up, 1 down, 2 up-down, 3 random, 4 as played), step in 16th notes (0.5 = 32nds, 4/3 = 8th triplets), octaves 1..4, gate 0.05..1. Since minor version 1. |
| synth | 13 | `setArpLatch` | 0 or 1. Since minor version 1. |
| fx | 1 | `setChorus` | rate Hz, depth 0..1 |
| fx | 2 | `setDelay` | seconds ≤ 1.5, feedback 0..0.95, level 0..1 |
| fx | 3 | `setDelaySync` | left 16ths, right 16ths, feedback 0..0.95, level 0..1 |
| fx | 4 | `setTempo` | bpm 20..400 |
| fx | 5 | `setReverb` | size 0..1, level 0..1 |

Each effect is off at level or depth 0, and the dry signal always passes at full level. Effects run inside `SynthSource` and apply to the synth only. The Bluetooth stream is a pure input and never goes through them; that's the user's decision.

## Typed messages, not MIDI CCs, for settings

The bridge sends settings as `synth.param` and `fx.param`. MIDI CCs still pass through as `midi.event`, so both paths work and the last write wins.
- CCs are 7-bit. Typed messages carry real units: seconds, Hz, semitones, bpm.
- Only 8 settings have a CC: 71, 72, 73, 74, 75, 91, 93 and 94. Glide, tune, algorithm, sync delay and the rest have none.
- The CC scaling is internal to the synth and may change. The typed ids are a wire contract.
- A setting is one message with all its values. ADSR as CCs would be 4 separate events, applied across blocks.
- The ESP32's generative layer can still send CCs inside `midi.event` when it wants MIDI semantics, such as sweeping a filter like an external controller would.

## `engine.stats` body (24 bytes)

```
u32 blocks, u32 underruns, u32 dropped, u32 repeated   // Engine::Stats
u16 fifo_fill            // frames in Engine::fifo()
u8  buffering            // Engine::buffering()
u8  source               // wire value, as engine.source
u16 cpu_x100             // AudioProcessorUsageMax() × 100
u16 crc_errors           // bridge frames the Teensy rejected; wraps
```

## `link.error` codes

`rseq` names the batch that held the message.

| Code | Meaning | `detail` |
|---|---|---|
| 1 | Major version mismatch | the receiver's major version |
| 2 | Bad message: body too short for its type, unknown id or out-of-range value | message type |
| 3 | Busy: a queue was full, so the message was dropped | message type |

## Busy

- **Checked before anything is applied:** for `midi.event`, the dispatcher checks that the queue has room for all `count` events (`256 − queue().size() ≥ count`) before it posts any of them. If it doesn't, the whole message is dropped, so a `midi.event` is all or nothing.
- **Settings:** a full settings queue drops the one `synth.param` or `fx.param` message.
- **Queue sharing is safe:** USB MIDI shares the MIDI queue, but from the same `loop()`, so it's still one producer.
- **The batch is still accepted:** `rack` advances, and Busy is reported in `link.error` 3.
- **What the master re-sends:** the latest value of that `synth.param` or `fx.param` id, in its next batch. For `midi.event`, it re-sends only the note-offs, because a late note-on is worse than a missed one.
