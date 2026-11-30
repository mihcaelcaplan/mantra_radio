// One channel-voice MIDI message, tagged with where it came from.
#pragma once

#include <cstdint>

namespace midi {

enum class Source : uint8_t {
  Usb,     // USB MIDI device port (DAW, keyboard on the Teensy's USB)
  Bridge,  // from the ESP32 over the bridge (generative layer, phase 2)
  Local,   // generated on the Teensy itself (tests, demo sequences)
};

enum class Type : uint8_t {
  NoteOff = 0x80,
  NoteOn = 0x90,
  PolyPressure = 0xA0,
  ControlChange = 0xB0,
  ProgramChange = 0xC0,
  ChannelPressure = 0xD0,
  PitchBend = 0xE0,
};

struct Event {
  Type type;
  uint8_t channel;  // 0..15
  uint8_t data1;    // note, cc number, program, pressure
  uint8_t data2;    // velocity, cc value; unused for 1-byte messages
  Source source;

  // Pitch bend as a signed value, -8192..8191.
  int16_t bend() const { return static_cast<int16_t>(((data2 << 7) | data1) - 8192); }

  static Event noteOn(uint8_t ch, uint8_t note, uint8_t vel, Source s = Source::Local) {
    return {Type::NoteOn, ch, note, vel, s};
  }
  static Event noteOff(uint8_t ch, uint8_t note, uint8_t vel = 0, Source s = Source::Local) {
    return {Type::NoteOff, ch, note, vel, s};
  }
  static Event cc(uint8_t ch, uint8_t num, uint8_t val, Source s = Source::Local) {
    return {Type::ControlChange, ch, num, val, s};
  }
  static Event pitchBend(uint8_t ch, int16_t value, Source s = Source::Local) {
    uint16_t v = static_cast<uint16_t>(value + 8192) & 0x3fff;
    return {Type::PitchBend, ch, static_cast<uint8_t>(v & 0x7f), static_cast<uint8_t>(v >> 7), s};
  }
};

}  // namespace midi
