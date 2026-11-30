// Bridge frames (docs/bridge.md, "Framing"). One frame per transfer, at
// offset 0, zero-padded to kTransferSize. All fields little-endian.
//
//   0  2  magic 0x4D 0x52 ("MR")      10 2  credit
//   2  1  version                     12 2  len (payload bytes, multiple of 4)
//   3  1  flags                       14 2  reserved (0)
//   4  2  seq   (frame count)         16 len payload
//   6  2  rseq  (reliable batch)      .. 4  crc32 over bytes 0 .. 16+len-1
//   8  2  rack  (last batch accepted from the other side)
#pragma once

#include <cstddef>
#include <cstdint>

namespace bridge {

constexpr size_t kTransferSize = 1024;
constexpr size_t kHeaderSize = 16;
constexpr size_t kCrcSize = 4;
constexpr size_t kMaxPayload = kTransferSize - kHeaderSize - kCrcSize;  // 1004
constexpr uint8_t kMagic0 = 0x4D;  // 'M'
constexpr uint8_t kMagic1 = 0x52;  // 'R'
constexpr uint8_t kVersion = 1;    // protocol major version

enum Flags : uint8_t {
  kFlagReliable = 1 << 0,  // payload is reliable batch rseq (see Reliable)
};

struct Header {
  uint8_t version = kVersion;
  uint8_t flags = 0;
  uint16_t seq = 0;     // frame number, +1 per frame sent; loss stats only
  uint16_t rseq = 0;    // reliable batch number, meaningful with kFlagReliable
  uint16_t rack = 0;    // last reliable batch accepted from the other side
  uint16_t credit = 0;  // slave -> master: free fifo frames; 0 from master
  uint16_t len = 0;     // payload bytes, 0..kMaxPayload, multiple of 4
};

enum class DecodeError : uint8_t {
  None,
  Short,      // fewer bytes than the header (or header + len + crc) needs
  BadMagic,
  BadLength,  // len > kMaxPayload or not a multiple of 4
  BadCrc,
};

const char* toString(DecodeError e);

// Total encoded size of a frame with this payload length.
constexpr size_t frameSize(size_t len) { return kHeaderSize + len + kCrcSize; }

// Writes header + payload + CRC to out. h.len gives the payload length.
// In-place is supported: build the payload at out + kHeaderSize and pass
// that as payload (zero-copy into a TX buffer).
// Returns bytes written, or 0 if h.len is invalid or outCap is too small.
size_t encode(const Header& h, const uint8_t* payload, uint8_t* out, size_t outCap);

// encode() into a kTransferSize buffer, zero-padding the rest.
bool encodeTransfer(const Header& h, const uint8_t* payload, uint8_t out[kTransferSize]);

// Decodes the frame at the start of in[0..n). On success fills h and points
// payload into in (h.len bytes). Does not judge the version: the handshake
// needs to see frames from other versions.
DecodeError decode(const uint8_t* in, size_t n, Header& h, const uint8_t*& payload);

// Little-endian helpers, also for message bodies.
inline void putU16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
}
inline void putU32(uint8_t* p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
inline uint16_t getU16(const uint8_t* p) {
  return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
inline uint32_t getU32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// Next reliable batch number. 0 means "none yet", so the count wraps 65535 -> 1.
inline uint16_t nextRseq(uint16_t r) { return r == 65535 ? 1 : static_cast<uint16_t>(r + 1); }

// 16-bit serial-number arithmetic (RFC 1982): true if a is after b.
inline bool seqAfter(uint16_t a, uint16_t b) {
  return a != b && static_cast<uint16_t>(a - b) < 0x8000;
}

}  // namespace bridge
