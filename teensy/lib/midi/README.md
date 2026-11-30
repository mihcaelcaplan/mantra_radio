# midi

MIDI messaging for the Teensy as plain C++, header only: an event type, a byte-stream parser, and a lock-free queue that carries events from the main loop to the audio interrupt.

- `src/midi_event.h`: `midi::Event`, one channel-voice message tagged with where it came from.
- `src/midi_parser.h`: `midi::Parser`, raw MIDI 1.0 bytes in, `Event`s out.
- `src/event_queue.h`: `midi::EventQueue<N, T>`, a single-producer / single-consumer queue. `SynthSource` (`lib/synth`) uses it for MIDI events and for its sound settings.

## Public API

**`Event`**: `{Type type; uint8_t channel; uint8_t data1; uint8_t data2; Source source;}`

| | |
|------|------|
| `Type` | `NoteOff`, `NoteOn`, `PolyPressure`, `ControlChange`, `ProgramChange`, `ChannelPressure`, `PitchBend` (the MIDI status values, 0x80 to 0xE0) |
| `channel` | 0..15 |
| `data1`, `data2` | Note, CC number, program or pressure; velocity or CC value. `data2` is 0 for one-byte messages. |
| `Source` | `Usb` (Teensy USB MIDI), `Bridge` (from the ESP32), `Local` (made on the Teensy: tests, demos) |
| `bend()` | Pitch bend as -8192..8191 |
| `noteOn(ch, note, vel)`, `noteOff(ch, note)`, `cc(ch, num, val)`, `pitchBend(ch, value)` | Constructors; `Source` defaults to `Local` |

**`Parser`**: for byte streams such as the bridge or a DIN/UART port. Teensy USB MIDI arrives already parsed, so build `Event`s from `usbMIDI` directly.

| Call | Does |
|------|------|
| `Parser(Source)` | Every event it emits carries this source. |
| `feed(uint8_t b, Event& out)` | One byte in. Returns true and fills `out` when a message completes. |
| `reset()` | Forgets the running status and any partial message. |

It handles running status. It skips SysEx and system common messages. Real-time bytes (0xF8 and up) may arrive in the middle of a message without breaking it. Data bytes with no status are dropped.

**`EventQueue<N, T = Event>`**: N must be a power of two; T any trivially copyable type.

| Call | Side | Does |
|------|------|------|
| `push(const T&)` | Producer | False if full; the item is dropped and counted. |
| `pop(T&)` | Consumer | False if empty. |
| `size()` | Either | Items waiting. |
| `dropped()` | Either | Items lost to a full queue. |

## Threading and ISR rules

- One producer and one consumer per queue. In the firmware the main loop produces (USB MIDI, the bridge) and the audio interrupt consumes, draining the queue at the start of each block.
- If USB and the bridge are ever read from different contexts (for example the bridge from an interrupt), give each its own queue.
- `push()` and `pop()` never allocate or block, so either side may run in an interrupt.
- A `Parser` keeps state between bytes: use one per byte stream, from one context.

## Testing on host

```sh
make -C teensy/host test
```

The parser and queue are tested in `host/synth_test.cpp` (`testParser` and the tests that drive `SynthSource` through `post()`), with ASan and UBSan.
