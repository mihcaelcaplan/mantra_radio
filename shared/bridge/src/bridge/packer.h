// Builds one frame payload by the packing rule (docs/bridge.md, "Reliable
// delivery" step 5): the pending reliable batch goes in first, whole; then
// audio.frames fills what is left. So a frame never drops the batch, and
// audio only shrinks while a batch is in flight.
//
// The batch arrives pre-encoded (its R messages, as a MessageWriter wrote
// them); the packer doesn't know message bodies beyond audio.frames.
#pragma once

#include <cstddef>
#include <cstdint>

#include "bridge/frame.h"
#include "bridge/message.h"

namespace bridge {

constexpr uint8_t kMsgAudioFrames = 0x10;
constexpr size_t kAudioBodyHeader = 4;  // u16 count, u16 reserved
constexpr size_t kBytesPerFrame = 4;    // s16 L, s16 R
constexpr size_t kMaxAudioFrames = (kMaxPayload - kMessageHeader - kAudioBodyHeader) / kBytesPerFrame;  // 249

// Audio frames that fit beside `used` payload bytes.
constexpr size_t audioFramesThatFit(size_t used) {
  return used + kMessageHeader + kAudioBodyHeader + kBytesPerFrame > kMaxPayload
             ? 0
             : (kMaxPayload - used - kMessageHeader - kAudioBodyHeader) / kBytesPerFrame;
}

class FramePacker {
 public:
  explicit FramePacker(uint8_t* payload) : w_(payload) {}

  // 1. The batch: `bytes` of already-encoded messages (a multiple of 4).
  //    False if anything is already in the frame (the batch goes first), if
  //    it doesn't fit (a batch is never split), if it is malformed, or if it
  //    holds audio.frames (audio is never reliable).
  bool addBatch(const uint8_t* messages, size_t bytes);

  // Other U messages (stats, log, hello), after the batch.
  MessageWriter& writer() { return w_; }

  // 2. Audio last: how many frames fit now.
  size_t audioRoom() const { return audioFramesThatFit(w_.size()); }

  // Appends audio.frames with min(count, audioRoom()) interleaved L/R frames,
  // little-endian. Returns the number of frames packed (0 adds nothing).
  size_t addAudio(const int16_t* interleaved, size_t count);

  size_t size() const { return w_.size(); }  // the frame's len

 private:
  MessageWriter w_;
};

}  // namespace bridge
