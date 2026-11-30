// Message bodies the ESP32 host sim needs, per docs/bridge/ (link.hello,
// audio.frames, engine.stats). Local to the sim until the shared bridge
// library grows its own body codecs; move them there then.
#pragma once

#include <cstdint>
#include <cstring>

#include "bridge/frame.h"
#include "bridge/message.h"

namespace sim {

enum Msg : uint8_t {
  kHello = 0x01,
  kError = 0x02,
  kLog = 0x03,
  kAudio = 0x10,
  kEngineStats = 0x60,
  kSynthStatus = 0x61,
};

constexpr uint16_t kVersionMinor = 0;

struct Hello {
  uint16_t versionMinor = kVersionMinor;
  uint16_t maxPayload = bridge::kMaxPayload;
  uint32_t caps = 0;
  char build[16] = {};
};
constexpr uint16_t kHelloSize = 24;

inline void encodeHello(const Hello& h, uint8_t* b) {
  bridge::putU16(b, h.versionMinor);
  bridge::putU16(b + 2, h.maxPayload);
  bridge::putU32(b + 4, h.caps);
  std::memcpy(b + 8, h.build, 16);
}
inline bool decodeHello(const bridge::Message& m, Hello& h) {
  if (m.n < kHelloSize) return false;
  h.versionMinor = bridge::getU16(m.body);
  h.maxPayload = bridge::getU16(m.body + 2);
  h.caps = bridge::getU32(m.body + 4);
  std::memcpy(h.build, m.body + 8, 16);
  h.build[15] = 0;
  return true;
}

struct EngineStats {
  uint32_t blocks = 0, underruns = 0, dropped = 0, repeated = 0;
  uint16_t fifoFill = 0;
  uint8_t buffering = 0, source = 0;
  uint16_t cpuX100 = 0, crcErrors = 0;
};
constexpr uint16_t kEngineStatsSize = 24;

inline void encodeStats(const EngineStats& s, uint8_t* b) {
  bridge::putU32(b, s.blocks);
  bridge::putU32(b + 4, s.underruns);
  bridge::putU32(b + 8, s.dropped);
  bridge::putU32(b + 12, s.repeated);
  bridge::putU16(b + 16, s.fifoFill);
  b[18] = s.buffering;
  b[19] = s.source;
  bridge::putU16(b + 20, s.cpuX100);
  bridge::putU16(b + 22, s.crcErrors);
}
inline bool decodeStats(const bridge::Message& m, EngineStats& s) {
  if (m.n < kEngineStatsSize) return false;
  s.blocks = bridge::getU32(m.body);
  s.underruns = bridge::getU32(m.body + 4);
  s.dropped = bridge::getU32(m.body + 8);
  s.repeated = bridge::getU32(m.body + 12);
  s.fifoFill = bridge::getU16(m.body + 16);
  s.buffering = m.body[18];
  s.source = m.body[19];
  s.cpuX100 = bridge::getU16(m.body + 20);
  s.crcErrors = bridge::getU16(m.body + 22);
  return true;
}

}  // namespace sim
