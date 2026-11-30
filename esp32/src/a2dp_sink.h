// Bluetooth A2DP sink (Bluedroid, Classic BT): the phone's audio in, as
// 16-bit stereo PCM, for the bridge's hold buffer. Skeleton: no AVRCP, no
// volume, just-works pairing. Not yet run on hardware.
//
// Uses IDF's internal SBC decoder via the legacy PCM callback
// (esp_a2dp_legacy_api.h). IDF plans to remove that decoder; moving to an
// external one is an open question (docs/bridge/open-questions.md).
//
// Only 44.1 kHz is accepted. A 48 kHz stream is logged and its audio
// dropped, until the 48k question is settled.
#pragma once

#include <cstddef>
#include <cstdint>

namespace a2dp {

// Starts the BT controller, Bluedroid and the sink, discoverable as `name`.
bool start(const char* name);

// Pulls up to maxFrames of interleaved stereo PCM that arrived since the
// last call. Never blocks. Call from one task only (the bridge task).
size_t read(int16_t* interleaved, size_t maxFrames);

struct Status {
  bool connected = false;
  bool streaming = false;
  uint32_t sampleRate = 0;       // from the codec configuration; 0 = none yet
  uint32_t rejectedBytes = 0;    // audio dropped: sample rate not 44.1 kHz
  uint32_t overflowBytes = 0;    // audio dropped: the hand-off ring was full
};
Status status();

}  // namespace a2dp
