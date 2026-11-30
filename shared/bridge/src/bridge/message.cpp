#include "bridge/message.h"

#include <cstring>

namespace bridge {

uint8_t* MessageWriter::reserve(uint8_t type, uint16_t n) {
  const size_t space = messageSpace(n);
  if (space > room()) return nullptr;
  uint8_t* p = buf_ + used_;
  p[0] = type;
  p[1] = 0;
  putU16(p + 2, n);
  std::memset(p + kMessageHeader + n, 0, align4(n) - n);
  used_ += space;
  return p + kMessageHeader;
}

bool MessageWriter::add(uint8_t type, const void* body, uint16_t n) {
  if (n > 0 && body == nullptr) return false;
  uint8_t* p = reserve(type, n);
  if (!p) return false;
  if (n > 0) std::memcpy(p, body, n);
  return true;
}

bool MessageReader::next(Message& m) {
  if (malformed_ || pos_ + kMessageHeader > len_) return false;
  const uint8_t* p = buf_ + pos_;
  const uint16_t n = getU16(p + 2);
  if (pos_ + kMessageHeader + n > len_) {
    malformed_ = true;
    return false;
  }
  m.type = p[0];
  m.n = n;
  m.body = p + kMessageHeader;
  pos_ += messageSpace(n);
  return true;
}

}  // namespace bridge
