#include "bridge/stream_parser.h"

#include <cstring>

namespace bridge {

void StreamParser::drop(size_t n) {
  if (n >= have_) {
    have_ = 0;
    return;
  }
  std::memmove(buf_, buf_ + n, have_ - n);
  have_ -= n;
}

bool StreamParser::tryFrame() {
  for (;;) {
    // Hunt for the magic at the front.
    size_t i = 0;
    while (i < have_ && !(buf_[i] == kMagic0 && (i + 1 == have_ || buf_[i + 1] == kMagic1))) ++i;
    if (i > 0) {
      stats_.skipped += i;
      drop(i);
    }
    if (have_ < kHeaderSize) return false;

    const uint8_t* p;
    Header h;
    switch (decode(buf_, have_, h, p)) {
      case DecodeError::None:
        header_ = h;
        payload_ = p;
        stats_.frames++;
        consumeFirst_ = true;
        return true;
      case DecodeError::Short:
        return false;  // wait for more bytes
      case DecodeError::BadLength:
        stats_.badLength++;
        drop(1);  // false magic: rescan from the next byte
        break;
      case DecodeError::BadCrc:
        stats_.badCrc++;
        drop(1);
        break;
      case DecodeError::BadMagic:  // can't happen after the hunt
        drop(1);
        break;
    }
  }
}

bool StreamParser::feed(uint8_t b) {
  if (consumeFirst_) {
    drop(frameSize(header_.len));
    consumeFirst_ = false;
  }
  // Defensive only: tryFrame() never leaves a full buffer undecided (a
  // 1024-byte buffer either decodes or fails and drops a byte).
  if (have_ == sizeof(buf_)) drop(1);
  buf_[have_++] = b;
  return tryFrame();
}

size_t StreamParser::feed(const uint8_t* data, size_t n, FrameFn onFrame, void* ctx) {
  size_t frames = 0;
  for (size_t i = 0; i < n; ++i) {
    if (feed(data[i])) {
      frames++;
      if (onFrame) onFrame(header_, payload_, ctx);
    }
  }
  return frames;
}

}  // namespace bridge
