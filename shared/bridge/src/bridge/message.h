// Messages inside a frame payload (docs/bridge.md, "Framing"):
//
//   0 1 type   1 1 reserved   2 2 n (body bytes, no padding)   4 n body
//
// then zero padding to the next 4-byte boundary. The payload length (frame
// len) includes all padding, so it is always a multiple of 4.
//
// Only the container lives here; message bodies come later.
#pragma once

#include <cstddef>
#include <cstdint>

#include "bridge/frame.h"

namespace bridge {

constexpr size_t kMessageHeader = 4;

constexpr size_t align4(size_t n) { return (n + 3) & ~static_cast<size_t>(3); }

// Space a message with an n-byte body takes in the payload, padding included.
constexpr size_t messageSpace(size_t n) { return kMessageHeader + align4(n); }

struct Message {
  uint8_t type = 0;
  uint16_t n = 0;  // body length
  const uint8_t* body = nullptr;
};

// Appends messages to a payload buffer of kMaxPayload bytes.
class MessageWriter {
 public:
  explicit MessageWriter(uint8_t* payload, size_t cap = kMaxPayload) : buf_(payload), cap_(cap) {}

  // Adds a message and copies its body. False (nothing written) if it doesn't fit.
  bool add(uint8_t type, const void* body, uint16_t n);

  // Adds a message and returns its body for the caller to fill in place
  // (e.g. audio frames). Padding is already zeroed. Null if it doesn't fit.
  uint8_t* reserve(uint8_t type, uint16_t n);

  size_t size() const { return used_; }  // the frame's len; a multiple of 4
  size_t room() const { return cap_ - used_; }
  // Largest body that still fits.
  size_t maxBody() const { return room() < kMessageHeader ? 0 : room() - kMessageHeader; }
  void clear() { used_ = 0; }

 private:
  uint8_t* buf_;
  size_t cap_;
  size_t used_ = 0;
};

// Walks the messages in a decoded payload.
class MessageReader {
 public:
  MessageReader(const uint8_t* payload, size_t len) : buf_(payload), len_(len) {}

  // Next message, or false at the end. If a message header claims more
  // bytes than are left, reading stops and malformed() becomes true.
  bool next(Message& m);
  bool malformed() const { return malformed_; }

 private:
  const uint8_t* buf_;
  size_t len_;
  size_t pos_ = 0;
  bool malformed_ = false;
};

}  // namespace bridge
