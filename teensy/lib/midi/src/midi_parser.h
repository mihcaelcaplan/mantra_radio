// MIDI 1.0 byte-stream parser: raw bytes in, channel-voice Events out.
//
// For byte streams such as the bridge or a DIN/UART port. (Teensy USB MIDI
// arrives already parsed; build Events from usbMIDI directly.) Handles running
// status. Skips SysEx, system common and real-time messages; real-time bytes
// may appear mid-message without breaking it.
#pragma once

#include <cstdint>

#include "midi_event.h"

namespace midi {

class Parser {
 public:
  explicit Parser(Source source) : source_(source) {}

  // Feed one byte. Returns true and fills `out` when a message completes.
  bool feed(uint8_t b, Event& out) {
    if (b >= 0xF8) return false;  // real-time: ignore, keep state
    if (b & 0x80) {               // status byte
      if (b >= 0xF0) {            // SysEx / system common: skip its data
        status_ = 0;
        count_ = 0;
        return false;
      }
      status_ = b;
      count_ = 0;
      return false;
    }
    if (status_ == 0) return false;  // data with no status: drop

    data_[count_++] = b;
    const uint8_t hi = status_ & 0xF0;
    const uint8_t need = (hi == 0xC0 || hi == 0xD0) ? 1 : 2;
    if (count_ < need) return false;

    count_ = 0;  // running status: keep status_ for the next message
    out.type = static_cast<Type>(hi);
    out.channel = status_ & 0x0F;
    out.data1 = data_[0];
    out.data2 = need == 2 ? data_[1] : 0;
    out.source = source_;
    return true;
  }

  void reset() { status_ = 0; count_ = 0; }

 private:
  Source source_;
  uint8_t status_ = 0;
  uint8_t count_ = 0;
  uint8_t data_[2] = {0, 0};
};

}  // namespace midi
