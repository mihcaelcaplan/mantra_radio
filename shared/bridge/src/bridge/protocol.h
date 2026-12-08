// Message types, ids and bodies from docs/bridge/messages.md, as code.
// Shared by both firmwares and the host sims: one copy of every id and
// layout. Plain C++, no Teensy, ESP-IDF or engine types.
#pragma once

#include <cstdint>
#include <cstring>

#include "bridge/frame.h"
#include "bridge/message.h"

namespace bridge {
namespace msg {

// ---- Types. R = reliable (in a batch), U = unreliable.
enum Type : uint8_t {
  kHello = 0x01,         // M, S  U
  kError = 0x02,         // M, S  R (code 1: U)
  kLog = 0x03,           // S     U
  kLinkTest = 0x04,      // M, S  U  bench bring-up: counter + PRBS fill
  kLinkTestReport = 0x05,// S     U  slave's link.test receive counters
  kAudioFrames = 0x10,   // M     U
  kStreamControl = 0x11, // M     R
  kMidiEvent = 0x20,     // M     R
  kEngineSource = 0x30,  // M     R
  kEngineGain = 0x31,    // M     R
  kEngineTone = 0x32,    // M     R
  kSynthParam = 0x40,    // M     R
  kSynthVoice = 0x41,    // M     R
  kFxParam = 0x50,       // M     R
  kEngineStats = 0x60,   // S     U
  kSynthStatus = 0x61,   // S     U
  kStatusRequest = 0x62, // M     U
  kFwBegin = 0x80,       // M     R  Teensy firmware update: u32 size, u32 crc32
  kFwData = 0x81,        // M     R  u32 offset, then image bytes
  kFwCommit = 0x82,      // M     R  empty: check the image, install, reboot
  kFwStatus = 0x83,      // S     U  the update's state on the Teensy
  // 0x70..0x7F: host sims only, never on the real link.
  kSimClock = 0x70,      // M     U  master's virtual time (--virtual)
};

// True for types that travel only in reliable batches.
inline bool isReliable(uint8_t type) {
  switch (type) {
    case kError: case kStreamControl: case kMidiEvent: case kEngineSource: case kEngineGain:
    case kEngineTone: case kSynthParam: case kSynthVoice: case kFxParam:
    case kFwBegin: case kFwData: case kFwCommit:
      return true;
    default:
      return false;
  }
}

constexpr uint16_t kVersionMinor = 2;  // 1: synth.param 12 and 13 (arpeggiator); 2: fw.*

// ---- sim.clock (8 bytes, host only): the master's virtual time in samples
// at 44.1 kHz. A peer running on virtual time renders up to it before
// handling the frame's audio.
constexpr uint16_t kSimClockSize = 8;
inline void encodeClock(uint64_t samples, uint8_t* b) {
  putU32(b, static_cast<uint32_t>(samples));
  putU32(b + 4, static_cast<uint32_t>(samples >> 32));
}
inline bool decodeClock(const Message& m, uint64_t& samples) {
  if (m.n < kSimClockSize) return false;
  samples = getU32(m.body) | (static_cast<uint64_t>(getU32(m.body + 4)) << 32);
  return true;
}

// ---- link.test (bench bring-up, before any audio)
//
// Proves the SPI link, its mode and clock with full-width frames. Body:
//   u32 counter   sender's test frame number, +1 per frame
//   u32 reserved  0
//   fill          n - 8 bytes of PRBS seeded by the counter (testFill)
// Needs no handshake. A slave that receives link.test is in test mode: each
// reply carries its own link.test (its own counter, fill to the space left)
// and a link.test_report. The receiver of a link.test checks it with
// testCheck() and counts: ok, pattern errors (good CRC, wrong bytes), and
// missed / duplicate counters (gaps; a repeat = a stale or re-sent buffer).
// Frames with a bad CRC are counted by the receiver as CRC errors.
constexpr uint16_t kLinkTestHeader = 8;

// xorshift32, seeded from the counter (never 0). Byte i of the fill is the
// low byte of the (i+1)th state.
inline void testFill(uint32_t counter, uint8_t* out, size_t n) {
  uint32_t x = counter * 0x9E3779B9u + 0x6D2B79F5u;
  if (x == 0) x = 1;
  for (size_t i = 0; i < n; ++i) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    out[i] = static_cast<uint8_t>(x);
  }
}
// Writes a link.test body of n bytes (n >= kLinkTestHeader).
inline void encodeLinkTest(uint32_t counter, uint8_t* b, size_t n) {
  putU32(b, counter);
  putU32(b + 4, 0);
  testFill(counter, b + kLinkTestHeader, n - kLinkTestHeader);
}
// True if the body is long enough and its fill matches its counter.
inline bool checkLinkTest(const Message& m, uint32_t& counter) {
  if (m.n < kLinkTestHeader) return false;
  counter = getU32(m.body);
  const size_t n = m.n - kLinkTestHeader;
  uint32_t x = counter * 0x9E3779B9u + 0x6D2B79F5u;
  if (x == 0) x = 1;
  for (size_t i = 0; i < n; ++i) {
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    if (m.body[kLinkTestHeader + i] != static_cast<uint8_t>(x)) return false;
  }
  return true;
}

// Receive-side counters for link.test, kept by both ends.
struct LinkTestCounters {
  uint32_t ok = 0;             // link.test received, pattern correct
  uint32_t crcErrors = 0;      // frames with a bad CRC / magic / length
  uint32_t patternErrors = 0;  // good CRC, wrong fill or too short
  uint32_t missed = 0;         // counter gaps not explained by a CRC error: frames that never arrived
  uint32_t duplicates = 0;     // same counter again (stale or re-sent)
  uint32_t lastCounter = 0;
  bool any = false;            // lastCounter valid
  uint32_t crcAtLastOk = 0;    // local only (not on the wire): crcErrors at the last good link.test

  // Call for every link.test received in a good frame. A gap is first
  // explained by the CRC errors seen since the last good one (their counters
  // were lost with the frame); only the rest counts as missed.
  void received(bool patternOk, uint32_t counter) {
    if (!patternOk) {
      ++patternErrors;
      return;
    }
    ++ok;
    if (any) {
      if (counter == lastCounter) {
        ++duplicates;
      } else if (counter > lastCounter + 1) {
        const uint32_t gap = counter - lastCounter - 1;
        const uint32_t explained = crcErrors - crcAtLastOk;
        missed += gap > explained ? gap - explained : 0;
      }
    }
    crcAtLastOk = crcErrors;
    lastCounter = counter;
    any = true;
  }
};

// The link test's PASS rule, the one place it is defined (bring-up.md step
// 3): over a step of `sent` frames, the receiver saw no CRC, pattern or
// missed errors and at least 95% arrived ok. Duplicates are reported but
// not judged: a READY-backstop re-send legitimately repeats a counter. Use
// counters for one step (difference the slave's cumulative report).
inline bool linkTestPass(const LinkTestCounters& c, uint32_t sent) {
  return sent > 0 && c.crcErrors == 0 && c.patternErrors == 0 && c.missed == 0 &&
         static_cast<uint64_t>(c.ok) * 100 + 200 >= static_cast<uint64_t>(sent) * 95;
}

// ---- link.test_report (24 bytes, slave -> master): the slave's counters.
constexpr uint16_t kLinkTestReportSize = 24;
inline void encode(const LinkTestCounters& c, uint8_t* b) {
  putU32(b, c.ok);
  putU32(b + 4, c.crcErrors);
  putU32(b + 8, c.patternErrors);
  putU32(b + 12, c.missed);
  putU32(b + 16, c.duplicates);
  putU32(b + 20, c.lastCounter);
}
inline bool decode(const Message& m, LinkTestCounters& c) {
  if (m.n < kLinkTestReportSize) return false;
  c.ok = getU32(m.body);
  c.crcErrors = getU32(m.body + 4);
  c.patternErrors = getU32(m.body + 8);
  c.missed = getU32(m.body + 12);
  c.duplicates = getU32(m.body + 16);
  c.lastCounter = getU32(m.body + 20);
  c.any = true;
  return true;
}

// ---- link.hello (24 bytes)
enum Caps : uint32_t { kCapStream = 1u << 0, kCapSynth = 1u << 1, kCapFx = 1u << 2, kCapFwUpdate = 1u << 3 };
struct Hello {
  uint16_t versionMinor = kVersionMinor;
  uint16_t maxPayload = kMaxPayload;
  uint32_t caps = 0;
  char build[16] = {};
};
constexpr uint16_t kHelloSize = 24;
inline void encode(const Hello& h, uint8_t* b) {
  putU16(b, h.versionMinor);
  putU16(b + 2, h.maxPayload);
  putU32(b + 4, h.caps);
  std::memcpy(b + 8, h.build, 16);
}
inline bool decode(const Message& m, Hello& h) {
  if (m.n < kHelloSize) return false;
  h.versionMinor = getU16(m.body);
  h.maxPayload = getU16(m.body + 2);
  h.caps = getU32(m.body + 4);
  std::memcpy(h.build, m.body + 8, 16);
  h.build[15] = 0;
  return true;
}

// ---- link.error (4 bytes)
enum ErrorCode : uint8_t { kErrVersion = 1, kErrBadMessage = 2, kErrBusy = 3 };
constexpr uint16_t kErrorSize = 4;
inline void encodeError(uint8_t code, uint8_t detail, uint16_t rseq, uint8_t* b) {
  b[0] = code;
  b[1] = detail;
  putU16(b + 2, rseq);
}

// ---- stream.control (1 byte)
enum StreamOp : uint8_t { kStreamStart = 0, kStreamStop = 1, kStreamFlush = 2 };

// ---- engine.source wire values (independent of the C++ enum order)
enum SourceWire : uint8_t { kSrcSilence = 0, kSrcTone = 1, kSrcSynth = 2, kSrcStream = 3 };

// ---- midi.event: u8 count, 3 reserved, then count x {type, channel, d1, d2}
constexpr uint16_t kMidiHeader = 4;
constexpr uint16_t kMidiEventSize = 4;

// ---- synth.param / fx.param: u8 id, 3 reserved, f32 v[4] (20 bytes)
constexpr uint16_t kParamSize = 20;
struct Param {
  uint8_t id = 0;
  float v[4] = {0, 0, 0, 0};
};
inline float getF32(const uint8_t* p) {
  uint32_t u = getU32(p);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}
inline void putF32(uint8_t* p, float f) {
  uint32_t u;
  std::memcpy(&u, &f, 4);
  putU32(p, u);
}
inline void encode(const Param& p, uint8_t* b) {
  b[0] = p.id;
  b[1] = b[2] = b[3] = 0;
  for (int i = 0; i < 4; ++i) putF32(b + 4 + 4 * i, p.v[i]);
}
inline bool decode(const Message& m, Param& p) {
  if (m.n < kParamSize) return false;
  p.id = m.body[0];
  for (int i = 0; i < 4; ++i) p.v[i] = getF32(m.body + 4 + 4 * i);
  return true;
}

enum SynthParamId : uint8_t {
  kSynthAdsr = 1, kSynthClearAdsr = 2, kSynthFilter = 3, kSynthBrightness = 4, kSynthVibrato = 5,
  kSynthTremolo = 6, kSynthGlide = 7, kSynthMono = 8, kSynthTune = 9, kSynthAlgorithm = 10,
  kSynthFeedback = 11, kSynthArp = 12, kSynthArpLatch = 13,
};
// kSynthArp v[0]: arpeggiator mode, -1 = off.
enum ArpModeWire : uint8_t { kArpUp = 0, kArpDown = 1, kArpUpDown = 2, kArpRandom = 3, kArpPlayed = 4 };
enum FxParamId : uint8_t { kFxChorus = 1, kFxDelay = 2, kFxDelaySync = 3, kFxTempo = 4, kFxReverb = 5 };

// ---- synth.voice: u8 format, 3 reserved, data
enum VoiceFormat : uint8_t { kVoiceVced = 0, kVoicePacked = 1 };
constexpr uint16_t kVoiceHeader = 4;
constexpr uint16_t kVcedSize = 155;
constexpr uint16_t kPackedSize = 128;

// ---- engine.stats (24 bytes)
struct EngineStats {
  uint32_t blocks = 0, underruns = 0, dropped = 0, repeated = 0;
  uint16_t fifoFill = 0;
  uint8_t buffering = 0, source = 0;
  uint16_t cpuX100 = 0, crcErrors = 0;
};
constexpr uint16_t kEngineStatsSize = 24;
inline void encode(const EngineStats& s, uint8_t* b) {
  putU32(b, s.blocks);
  putU32(b + 4, s.underruns);
  putU32(b + 8, s.dropped);
  putU32(b + 12, s.repeated);
  putU16(b + 16, s.fifoFill);
  b[18] = s.buffering;
  b[19] = s.source;
  putU16(b + 20, s.cpuX100);
  putU16(b + 22, s.crcErrors);
}
inline bool decode(const Message& m, EngineStats& s) {
  if (m.n < kEngineStatsSize) return false;
  s.blocks = getU32(m.body);
  s.underruns = getU32(m.body + 4);
  s.dropped = getU32(m.body + 8);
  s.repeated = getU32(m.body + 12);
  s.fifoFill = getU16(m.body + 16);
  s.buffering = m.body[18];
  s.source = m.body[19];
  s.cpuX100 = getU16(m.body + 20);
  s.crcErrors = getU16(m.body + 22);
  return true;
}

// ---- synth.status (12 bytes)
struct SynthStatus {
  uint8_t notesPlaying = 0, effectsOk = 0;
  uint32_t midiDropped = 0, settingsDropped = 0;
};
constexpr uint16_t kSynthStatusSize = 12;
inline void encode(const SynthStatus& s, uint8_t* b) {
  b[0] = s.notesPlaying;
  b[1] = s.effectsOk;
  b[2] = b[3] = 0;
  putU32(b + 4, s.midiDropped);
  putU32(b + 8, s.settingsDropped);
}
inline bool decode(const Message& m, SynthStatus& s) {
  if (m.n < kSynthStatusSize) return false;
  s.notesPlaying = m.body[0];
  s.effectsOk = m.body[1];
  s.midiDropped = getU32(m.body + 4);
  s.settingsDropped = getU32(m.body + 8);
  return true;
}

// ---- Teensy firmware update (fw.*), see messages.md
//
// fw.begin  u32 size, u32 crc32 (crc32.h over the whole image)
// fw.data   u32 offset, then the bytes; offsets come in order, no gaps
// fw.commit empty
// fw.status u8 state, u8 error, u16 reserved, u32 written, u32 size (12 B)
//
// The image is the raw flash image from address 0x60000000, as in the .hex
// PlatformIO builds (the upload page converts it). The Teensy accepts it
// only if it is a Teensy 4 boot image and contains kFwImageId: firmware
// without the updater could never be updated this way again.
constexpr uint16_t kFwBeginSize = 8;
constexpr uint16_t kFwDataHeader = 4;
constexpr uint16_t kFwChunk = 512;  // data bytes per fw.data: 8 per 4 KB sector
constexpr uint16_t kFwStatusSize = 12;
constexpr char kFwImageId[] = "mantra-radio teensy41 fw-update v1";

enum FwState : uint8_t { kFwIdle = 0, kFwReceiving = 1, kFwInstalling = 2, kFwFailed = 3 };
enum FwError : uint8_t {
  kFwOk = 0,
  kFwTooBig = 1,      // size 0 or larger than the Teensy's buffer
  kFwBadOffset = 2,   // fw.data out of order, past the size, or without fw.begin
  kFwFlash = 3,       // erase or write failed (read back differs)
  kFwIncomplete = 4,  // fw.commit before all bytes arrived
  kFwBadCrc = 5,
  kFwNotImage = 6,    // no Teensy 4 boot header, or no kFwImageId
};

inline const char* fwErrorText(uint8_t e) {
  switch (e) {
    case kFwOk: return "ok";
    case kFwTooBig: return "image too big";
    case kFwBadOffset: return "data out of order";
    case kFwFlash: return "flash write failed";
    case kFwIncomplete: return "image incomplete";
    case kFwBadCrc: return "crc mismatch";
    case kFwNotImage: return "not a mantra radio Teensy 4.1 image";
    default: return "unknown error";
  }
}

struct FwStatus {
  uint8_t state = kFwIdle, error = kFwOk;
  uint32_t written = 0, size = 0;
};
inline void encode(const FwStatus& s, uint8_t* b) {
  b[0] = s.state;
  b[1] = s.error;
  b[2] = b[3] = 0;
  putU32(b + 4, s.written);
  putU32(b + 8, s.size);
}
inline bool decode(const Message& m, FwStatus& s) {
  if (m.n < kFwStatusSize) return false;
  s.state = m.body[0];
  s.error = m.body[1];
  s.written = getU32(m.body + 4);
  s.size = getU32(m.body + 8);
  return true;
}

// True if `image` looks like a Teensy 4 flash image that carries the
// updater: FlexSPI config block tag "FCFB" at 0, IVT header at 0x1000
// (teensy4/bootdata.c), and kFwImageId somewhere in it.
inline bool isUpdatableImage(const uint8_t* image, uint32_t size) {
  if (size < 0x2000 || getU32(image) != 0x42464346u || getU32(image + 0x1000) != 0x432000D1u) return false;
  const size_t idLen = sizeof(kFwImageId) - 1;
  for (uint32_t i = 0; i + idLen <= size; ++i)
    if (image[i] == kFwImageId[0] && std::memcmp(image + i, kFwImageId, idLen) == 0) return true;
  return false;
}

}  // namespace msg
}  // namespace bridge
