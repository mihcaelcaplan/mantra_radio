// Finds frames in a byte stream, for transports without CS framing (a socket,
// a UART, a capture file). SPI transfers don't need it: there the frame is
// always at byte 0 (use decode()).
//
// Feed bytes in; it hunts for the magic, waits for header + len + CRC, and
// checks the CRC. On a bad CRC or length it resyncs by rescanning from the
// byte after the false magic, so a corrupt frame costs only itself. The
// zero padding of fixed-size transfers is skipped as noise.
//
// Resync memmoves the buffer a byte at a time (up to ~1 MB of moves for a
// bad frame). Fine for host sockets; for a UART on the ESP32, switch to a
// ring buffer or read index first.
#pragma once

#include <cstddef>
#include <cstdint>

#include "bridge/frame.h"

namespace bridge {

class StreamParser {
 public:
  struct Stats {
    uint32_t frames = 0;     // good frames
    uint32_t badCrc = 0;
    uint32_t badLength = 0;
    uint32_t skipped = 0;    // bytes discarded while hunting for magic
  };

  // Feed one byte. True when a good frame is complete: header() and
  // payload() describe it until the next feed().
  bool feed(uint8_t b);

  // Feed many bytes; calls onFrame(header, payload, ctx) per good frame.
  // Returns the number of good frames.
  using FrameFn = void (*)(const Header& h, const uint8_t* payload, void* ctx);
  size_t feed(const uint8_t* data, size_t n, FrameFn onFrame, void* ctx);

  const Header& header() const { return header_; }
  const uint8_t* payload() const { return payload_; }
  const Stats& stats() const { return stats_; }
  void reset() {
    have_ = 0;
    consumeFirst_ = false;
  }

 private:
  void drop(size_t n);  // discard n bytes from the front, keep the rest
  bool tryFrame();      // check buf_ for a complete frame, resyncing as needed

  uint8_t buf_[kTransferSize];
  size_t have_ = 0;
  bool consumeFirst_ = false;  // drop the last emitted frame on the next feed
  Header header_;
  const uint8_t* payload_ = nullptr;
  Stats stats_;
};

}  // namespace bridge
