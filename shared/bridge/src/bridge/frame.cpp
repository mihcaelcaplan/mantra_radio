#include "bridge/frame.h"

#include <cstring>

#include "bridge/crc32.h"

namespace bridge {

const char* toString(DecodeError e) {
  switch (e) {
    case DecodeError::None: return "ok";
    case DecodeError::Short: return "short";
    case DecodeError::BadMagic: return "bad magic";
    case DecodeError::BadLength: return "bad length";
    case DecodeError::BadCrc: return "bad crc";
  }
  return "?";
}

size_t encode(const Header& h, const uint8_t* payload, uint8_t* out, size_t outCap) {
  if (h.len > kMaxPayload || (h.len & 3) || outCap < frameSize(h.len)) return 0;
  if (h.len > 0 && payload == nullptr) return 0;
  out[0] = kMagic0;
  out[1] = kMagic1;
  out[2] = h.version;
  out[3] = h.flags;
  putU16(out + 4, h.seq);
  putU16(out + 6, h.rseq);
  putU16(out + 8, h.rack);
  putU16(out + 10, h.credit);
  putU16(out + 12, h.len);
  putU16(out + 14, 0);
  if (h.len > 0 && payload != out + kHeaderSize) std::memmove(out + kHeaderSize, payload, h.len);
  putU32(out + kHeaderSize + h.len, crc32(out, kHeaderSize + h.len));
  return frameSize(h.len);
}

bool encodeTransfer(const Header& h, const uint8_t* payload, uint8_t out[kTransferSize]) {
  size_t n = encode(h, payload, out, kTransferSize);
  if (n == 0) return false;
  std::memset(out + n, 0, kTransferSize - n);
  return true;
}

DecodeError decode(const uint8_t* in, size_t n, Header& h, const uint8_t*& payload) {
  if (n < kHeaderSize) return DecodeError::Short;
  if (in[0] != kMagic0 || in[1] != kMagic1) return DecodeError::BadMagic;
  const uint16_t len = getU16(in + 12);
  if (len > kMaxPayload || (len & 3)) return DecodeError::BadLength;
  if (n < frameSize(len)) return DecodeError::Short;
  if (getU32(in + kHeaderSize + len) != crc32(in, kHeaderSize + len)) return DecodeError::BadCrc;
  h.version = in[2];
  h.flags = in[3];
  h.seq = getU16(in + 4);
  h.rseq = getU16(in + 6);
  h.rack = getU16(in + 8);
  h.credit = getU16(in + 10);
  h.len = len;
  payload = in + kHeaderSize;
  return DecodeError::None;
}

}  // namespace bridge
