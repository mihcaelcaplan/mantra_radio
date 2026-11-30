#include "bridge/packer.h"

#include <cstring>

namespace bridge {

bool FramePacker::addBatch(const uint8_t* messages, size_t bytes) {
  if (w_.size() != 0) return false;  // the batch goes first
  if (bytes == 0) return true;
  if ((bytes & 3) || bytes > w_.room() || messages == nullptr) return false;
  // Validate it's a clean run of messages before copying it in.
  MessageReader r(messages, bytes);
  Message m;
  size_t seen = 0;
  while (r.next(m)) {
    if (m.type == kMsgAudioFrames) return false;
    seen += messageSpace(m.n);
  }
  if (r.malformed() || seen != bytes) return false;
  // Re-add message by message; the result is byte-identical to the input.
  MessageReader again(messages, bytes);
  while (again.next(m)) w_.add(m.type, m.body, m.n);
  return true;
}

size_t FramePacker::addAudio(const int16_t* interleaved, size_t count) {
  const size_t n = count < audioRoom() ? count : audioRoom();
  if (n == 0 || interleaved == nullptr) return 0;
  uint8_t* body = w_.reserve(kMsgAudioFrames, static_cast<uint16_t>(kAudioBodyHeader + n * kBytesPerFrame));
  if (!body) return 0;
  putU16(body, static_cast<uint16_t>(n));
  putU16(body + 2, 0);
  uint8_t* p = body + kAudioBodyHeader;
  for (size_t i = 0; i < 2 * n; ++i, p += 2) putU16(p, static_cast<uint16_t>(interleaved[i]));
  return n;
}

}  // namespace bridge
