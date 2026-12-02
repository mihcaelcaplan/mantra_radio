// bridge::Master against a scripted slave over LoopbackLink, on simulated
// time: handshake, the stream.control batch and its ack, credit limits,
// stale replies, version mismatch, the 500 ms re-handshake, peer reset.
#include <cstdio>
#include <cstring>
#include <vector>

#include "bridge/link_test.h"
#include "bridge/loopback.h"
#include "bridge/master.h"
#include "bridge/packer.h"
#include "bridge/protocol.h"
#include "bridge/settings_text.h"

using namespace bridge;

namespace {
int failures = 0;
int checks = 0;
#define CHECK(cond)                                                        \
  do {                                                                     \
    ++checks;                                                              \
    if (!(cond)) {                                                         \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++failures;                                                          \
    }                                                                      \
  } while (0)

// A minimal Teensy: answers hellos, accepts and acks batches, reports a
// credit, counts audio. Knobs let tests misbehave.
struct Slave {
  explicit Slave(LoopbackLink& l) : link(l) {}
  LoopbackLink& link;
  uint8_t version = kVersion;
  uint16_t credit = 16384;
  bool silent = false;       // stop re-arming (no replies at all)
  bool repeatReply = false;  // send the previous reply again (backstop)
  bool sayHelloNext = false; // peer reset: hello without being asked

  uint16_t seq = 0, lastAccepted = 0;
  uint32_t frames = 0, audioFrames = 0, maxAudioInFrame = 0, streamStarts = 0, dupBatches = 0;
  uint32_t errorsVersion = 0;
  uint32_t settings = 0, batchMaxBytes = 0;
  msg::Param lastSynth, lastFx;
  uint8_t lastSource = 0xFF;
  float lastGain = -1;
  bool busyOnce = false;     // answer the next settings batch with link.error 3 (Busy)
  bool busyMidiOnce = false; // same, for the next midi.event
  std::vector<Master::Midi> midi;  // every event applied, in order
  double* clock = nullptr;         // the rig's time, to stamp arrivals
  std::vector<double> midiAt;
  uint8_t reply[kTransferSize] = {};

  uint8_t busyType = 0;
  void build(bool hello) {
    uint8_t pl[kMaxPayload];
    MessageWriter w(pl);
    if (busyType) {
      msg::encodeError(msg::kErrBusy, busyType, lastAccepted, w.reserve(msg::kError, msg::kErrorSize));
      busyType = 0;
    }
    if (hello) {
      msg::Hello h;
      std::strncpy(h.build, "slave", sizeof(h.build) - 1);
      msg::encode(h, w.reserve(msg::kHello, msg::kHelloSize));
    }
    Header h;
    h.version = version;
    h.seq = seq++;
    h.rack = lastAccepted;
    h.credit = credit;
    h.len = static_cast<uint16_t>(w.size());
    encodeTransfer(h, pl, reply);
  }
  void begin() {
    build(false);
    link.slave().arm(reply);
  }
  // loop(): poll, dispatch, arm.
  void service() {
    uint8_t rx[kTransferSize];
    if (!link.slave().poll(rx)) return;
    ++frames;
    Header h;
    const uint8_t* p;
    bool hello = sayHelloNext;
    sayHelloNext = false;
    if (decode(rx, sizeof(rx), h, p) == DecodeError::None) {
      bool fresh = false;
      if (h.flags & kFlagReliable) {
        fresh = h.rseq == nextRseq(lastAccepted);
        if (fresh) lastAccepted = h.rseq;
        else ++dupBatches;
      }
      MessageReader r(p, h.len);
      Message m;
      uint32_t batchBytes = 0;
      while (r.next(m)) {
        if (fresh && msg::isReliable(m.type)) batchBytes += messageSpace(m.n);
        if (fresh && (m.type == msg::kSynthParam || m.type == msg::kFxParam) && busyOnce) {
          busyOnce = false;
          busyType = m.type;  // dropped: reply link.error 3
          continue;
        }
        if (fresh && m.type == msg::kMidiEvent && busyMidiOnce) {
          busyMidiOnce = false;
          busyType = m.type;
          continue;
        }
        if (fresh && m.type == msg::kMidiEvent) {
          for (uint8_t i = 0; i < m.body[0]; ++i) {
            const uint8_t* e = m.body + msg::kMidiHeader + i * msg::kMidiEventSize;
            midi.push_back(Master::Midi{e[0], e[1], e[2], e[3]});
            midiAt.push_back(clock ? *clock : 0);
          }
        }
        if (fresh && m.type == msg::kSynthParam) { msg::decode(m, lastSynth); ++settings; }
        if (fresh && m.type == msg::kFxParam) { msg::decode(m, lastFx); ++settings; }
        if (fresh && m.type == msg::kEngineSource) { lastSource = m.body[0]; ++settings; }
        if (fresh && m.type == msg::kEngineGain) { lastGain = msg::getF32(m.body); ++settings; }
        // link.error 1 travels outside batches (messages.md: "R (code 1: U)").
        const bool versionError = m.type == msg::kError && m.n >= 1 && m.body[0] == msg::kErrVersion;
        if (msg::isReliable(m.type) && !fresh && !versionError) continue;
        if (m.type == msg::kHello) {
          hello = true;
          lastAccepted = 0;
        }
        if (m.type == msg::kStreamControl && m.body[0] == msg::kStreamStart) ++streamStarts;
        if (m.type == msg::kError && m.body[0] == msg::kErrVersion) ++errorsVersion;
        if (m.type == msg::kAudioFrames) {
          uint32_t n = getU16(m.body);
          audioFrames += n;
          if (n > maxAudioInFrame) maxAudioInFrame = n;
        }
      }
      if (batchBytes > batchMaxBytes) batchMaxBytes = batchBytes;
    }
    if (silent) return;
    if (!repeatReply) build(hello);  // else: arm the same bytes again
    link.slave().arm(reply);
  }
};

struct Rig {
  LoopbackLink link;
  Slave slave{link};
  std::vector<int16_t> hold = std::vector<int16_t>(2 * 8192);
  Master::Config cfg;
  Master* master = nullptr;
  double t = 0;

  Rig() {
    cfg.hold = hold.data();
    cfg.holdFrames = 8192;
    cfg.build = "test";
    master = new Master(link.master(), cfg);
    slave.clock = &t;
    slave.begin();
  }
  ~Rig() { delete master; }

  // Run for `seconds` of simulated time, feeding a steady 44.1 kHz source.
  void run(double seconds, bool feed = true) {
    const double end = t + seconds;
    uint64_t arrived = static_cast<uint64_t>(t * 44100.0);
    int16_t f[2] = {1, -1};
    while (t < end) {
      if (feed) {
        const uint64_t due = static_cast<uint64_t>(t * 44100.0);
        for (; arrived < due; ++arrived) master->pushAudio(f, 1);
      }
      Master::Result r = master->poll(t);
      if (r == Master::Result::Idle) {
        t += 100e-6;
        continue;
      }
      t += 0.00082;
      slave.service();
    }
  }
};

void testHandshakeAndBatch() {
  Rig rig;
  rig.run(0.2);
  CHECK(rig.master->linked());
  CHECK(std::strcmp(rig.master->peer().build, "slave") == 0);
  CHECK(rig.slave.streamStarts == 1);  // applied once, despite resends
  CHECK(rig.master->stats().batchesAcked == 1);
  CHECK(rig.slave.audioFrames > 0);
  CHECK(rig.master->stats().peerResets == 0);
}

void testStreamsAndCredit() {
  Rig rig;
  rig.run(2.0);
  // Everything that arrived after the handshake went out; nothing dropped.
  CHECK(rig.master->stats().holdDrops == 0);
  CHECK(rig.master->held() < 256);
  CHECK(rig.slave.audioFrames + rig.master->held() > 2.0 * 44100 - 2000);
  CHECK(rig.slave.maxAudioInFrame <= kMaxAudioFrames);

  // Credit caps what's sent: with 100 free frames, no frame carries more.
  Rig small;
  small.slave.credit = 100;
  small.run(0.5);
  CHECK(small.slave.maxAudioInFrame <= 100);
  CHECK(small.slave.audioFrames > 0);
}

void testStaleReplies() {
  Rig rig;
  rig.run(0.2);
  rig.slave.repeatReply = true;  // every reply is the same bytes: a backstop
  rig.run(0.1);
  CHECK(rig.master->stats().staleReplies > 0);
  CHECK(rig.master->linked());
}

void testVersionMismatch() {
  Rig rig;
  rig.slave.version = 2;
  rig.run(0.2);
  CHECK(rig.master->versionMismatch());
  CHECK(!rig.master->linked());
  CHECK(rig.slave.errorsVersion > 0);  // link.error 1 sent
  CHECK(rig.slave.audioFrames == 0);
}

void testPeerReportsMismatch() {
  // The peer speaks our major version but says (link.error 1) it doesn't.
  Rig rig;
  rig.run(0.2);
  uint8_t pl[kMaxPayload];
  MessageWriter w(pl);
  msg::encodeError(msg::kErrVersion, 9, 0, w.reserve(msg::kError, msg::kErrorSize));
  Header h;
  h.seq = 999;
  h.rack = rig.slave.lastAccepted;
  h.len = static_cast<uint16_t>(w.size());
  encodeTransfer(h, pl, rig.slave.reply);
  rig.link.slave().arm(rig.slave.reply);  // replace the armed reply
  rig.master->poll(rig.t + 1.0);
  CHECK(rig.master->versionMismatch());
}

void testSilenceRehandshake() {
  Rig rig;
  rig.run(0.2);
  CHECK(rig.master->linked());
  // Replies keep coming but are garbage (CRC fails): no good frame.
  uint8_t junk[kTransferSize] = {};
  for (int i = 0; i < 60; ++i) {
    rig.link.slave().arm(junk);
    rig.master->poll(rig.t);
    uint8_t rx[kTransferSize];
    rig.link.slave().poll(rx);
    rig.t += 0.010;
  }
  CHECK(rig.master->stats().badReplies > 0);
  CHECK(rig.master->stats().rehandshakes == 1);
  CHECK(!rig.master->linked());
  rig.slave.begin();
  rig.run(0.2);  // and it comes back
  CHECK(rig.master->linked());
  CHECK(rig.slave.streamStarts == 2);
}

void testPeerReset() {
  Rig rig;
  rig.run(0.3);
  rig.slave.seq = 0;
  rig.slave.lastAccepted = 0;
  rig.slave.sayHelloNext = true;  // as a rebooted Teensy would
  rig.run(0.3);
  CHECK(rig.master->stats().peerResets == 1);
  CHECK(rig.master->linked());
  CHECK(rig.slave.streamStarts == 2);  // stream re-started after the reset
  CHECK(rig.master->stats().batchesAcked == 2);
}

// A backstop re-send of the reply that carried the peer's hello must not
// look like a peer reset (3e review): stale replies are skipped whole.
void testStaleHelloIsNotReset() {
  Rig rig;
  // Step one transfer at a time until the master has just linked; the
  // slave's current reply is then the one answering our last hello.
  for (int i = 0; i < 50 && !rig.master->linked(); ++i) {
    while (rig.master->poll(rig.t) == Master::Result::Idle) rig.t += 100e-6;
    rig.t += 0.00082;
    rig.slave.service();
  }
  CHECK(rig.master->linked());
  rig.slave.repeatReply = true;  // from now on, re-send that hello reply
  rig.run(0.05);
  CHECK(rig.master->stats().staleReplies > 3);
  CHECK(rig.master->stats().peerResets == 0);
  CHECK(rig.slave.streamStarts == 1);
  CHECK(rig.master->linked());
}

// A version mismatch doesn't latch: once the peer is re-flashed to our
// major version, the handshake completes without restarting the master.
void testVersionRecovery() {
  Rig rig;
  rig.slave.version = 2;
  rig.run(0.2);
  CHECK(rig.master->versionMismatch());
  CHECK(rig.slave.errorsVersion > 0);
  rig.slave.version = kVersion;  // re-flashed
  rig.run(0.2);
  CHECK(!rig.master->versionMismatch());
  CHECK(rig.master->linked());
  CHECK(rig.slave.streamStarts == 1);
  CHECK(rig.slave.audioFrames > 0);
}

// ---- settings

Master::Setting setting(const char* name, const char* values) {
  Master::Setting s;
  const char* err = nullptr;
  bool ok = text::parse(name, values, s, err);
  CHECK(ok);
  return s;
}

void testSettingsText() {
  Master::Setting s;
  const char* err = nullptr;
  CHECK(text::parse("filter", "1200,0.3", s, err) && s.type == msg::kSynthParam && s.p.id == msg::kSynthFilter);
  CHECK(s.p.v[0] == 1200.0f && s.p.v[1] == 0.3f);
  CHECK(text::parse("reverb", "0.7,0.25", s, err) && s.type == msg::kFxParam && s.p.id == msg::kFxReverb);
  CHECK(text::parse("adsr", "0.01,0.3,0.6,0.8", s, err) && s.p.v[3] == 0.8f);
  CHECK(text::parse("clearadsr", "", s, err) && s.p.id == msg::kSynthClearAdsr);
  CHECK(text::parse("algorithm", "-1", s, err) && s.p.v[0] == -1.0f);
  CHECK(text::parse("source", "stream", s, err) && s.type == msg::kEngineSource && s.p.v[0] == 3.0f);
  CHECK(text::parse("source", "2", s, err) && s.p.v[0] == 2.0f);
  CHECK(!text::parse("source", "radio", s, err));
  CHECK(!text::parse("source", "7", s, err));
  CHECK(!text::parse("nope", "1", s, err) && std::strcmp(err, "unknown setting") == 0);
  CHECK(!text::parse("filter", "1200", s, err) && std::strcmp(err, "wrong number of values") == 0);
  CHECK(!text::parse("filter", "1200,x", s, err));
  CHECK(!text::parse("adsr", "1,2,3,4,5", s, err));
  CHECK(!text::parse("gain", "0.5;", s, err));
}

void testSettingsSent() {
  Rig rig;
  rig.run(0.2);
  CHECK(rig.master->linked());
  // Queue a few, including two values for the same id: only the last goes.
  CHECK(rig.master->set(setting("filter", "800,0.1")));
  CHECK(rig.master->set(setting("filter", "1200,0.3")));
  CHECK(rig.master->set(setting("reverb", "0.7,0.25")));
  CHECK(rig.master->set(setting("source", "synth")));
  CHECK(rig.master->set(setting("gain", "0.8")));
  rig.run(0.05);
  CHECK(rig.slave.lastSynth.id == msg::kSynthFilter && rig.slave.lastSynth.v[0] == 1200.0f);
  CHECK(rig.slave.lastFx.id == msg::kFxReverb && rig.slave.lastFx.v[1] == 0.25f);
  CHECK(rig.slave.lastSource == 2 && rig.slave.lastGain == 0.8f);
  CHECK(rig.slave.settings == 4);  // coalesced: one filter
  CHECK(rig.master->settingsAcked() == 4 && rig.master->settingsPending() == 0);

  // Many at once: batches stay within 256 bytes, all arrive.
  const char* names[] = {"brightness", "glide", "mono", "tune", "algorithm", "feedback", "tempo"};
  const char* vals[] = {"0.4", "0.1", "1", "-2", "5", "3", "120"};
  for (int i = 0; i < 7; ++i) CHECK(rig.master->set(setting(names[i], vals[i])));
  CHECK(rig.master->set(setting("adsr", "0.01,0.3,0.6,0.8")));
  CHECK(rig.master->set(setting("vibrato", "5,0.2")));
  CHECK(rig.master->set(setting("tremolo", "4,0.1")));
  CHECK(rig.master->set(setting("chorus", "0.8,0.5")));
  CHECK(rig.master->set(setting("delay", "0.3,0.4,0.2")));
  rig.run(0.1);
  CHECK(rig.slave.settings == 4 + 12);
  CHECK(rig.slave.batchMaxBytes <= 256);
  CHECK(rig.master->settingsPending() == 0);
  CHECK(rig.slave.audioFrames > 0);  // audio kept flowing alongside
  CHECK(rig.master->stats().holdDrops == 0);
}

void testSettingsResentAfterReset() {
  Rig rig;
  rig.run(0.2);
  CHECK(rig.master->set(setting("filter", "1500,0.2")));
  rig.run(0.05);
  const uint32_t before = rig.slave.settings;
  rig.slave.seq = 0;
  rig.slave.lastAccepted = 0;
  rig.slave.lastSynth = msg::Param();
  rig.slave.sayHelloNext = true;  // the Teensy rebooted and forgot everything
  rig.run(0.3);
  CHECK(rig.master->stats().peerResets == 1);
  CHECK(rig.slave.settings == before + 1);  // filter sent again
  CHECK(rig.slave.lastSynth.id == msg::kSynthFilter && rig.slave.lastSynth.v[0] == 1500.0f);
}

void testArpSettingText() {
  Master::Setting s;
  const char* err = "";
  CHECK(text::parse("arp", "2,1,2,0.5", s, err));
  CHECK(s.type == msg::kSynthParam && s.p.id == msg::kSynthArp && s.p.v[0] == 2.0f && s.p.v[2] == 2.0f);
  CHECK(text::parse("arplatch", "1", s, err) && s.p.id == msg::kSynthArpLatch);
  Rig rig;
  rig.run(0.2);
  CHECK(rig.master->set(setting("arp", "-1,1,1,0.5")));
  rig.run(0.05);
  CHECK(rig.slave.lastSynth.id == msg::kSynthArp && rig.slave.lastSynth.v[0] == -1.0f);
}

void testSettingsBusy() {
  Rig rig;
  rig.run(0.2);
  rig.slave.busyOnce = true;  // the Teensy's settings queue is full once
  CHECK(rig.master->set(setting("brightness", "0.3")));
  rig.run(0.05);
  CHECK(rig.slave.settings == 1);  // re-sent after link.error 3, then applied
  CHECK(rig.slave.lastSynth.id == msg::kSynthBrightness && rig.slave.lastSynth.v[0] == 0.3f);
}

void testSettingsQueueAndInvalid() {
  LoopbackLink link;
  std::vector<int16_t> hold(2 * 64);
  Master::Config cfg;
  cfg.hold = hold.data();
  cfg.holdFrames = 64;
  Master m(link.master(), cfg);
  Master::Setting bad;
  bad.type = msg::kSynthParam;
  bad.p.id = 99;
  CHECK(!m.set(bad));
  bad.type = 0x77;
  CHECK(!m.set(bad));
  // The hand-off queue holds 32 until poll() drains it.
  int accepted = 0;
  for (int i = 0; i < 40; ++i) accepted += m.set(setting("gain", "0.5")) ? 1 : 0;
  CHECK(accepted == 32);
}

// ---- midi.event

Master::Midi on(uint8_t note) { return Master::Midi{0x90, 0, note, 100}; }
Master::Midi off(uint8_t note) { return Master::Midi{0x80, 0, note, 0}; }

void testMidiSent() {
  Rig rig;
  rig.run(0.2, false);  // linked, no audio: the idle 10 ms cadence
  CHECK(rig.master->linked());
  const double sentAt = rig.t;
  CHECK(rig.master->sendMidi(on(60)));
  CHECK(rig.master->sendMidi(on(64)));
  CHECK(rig.master->sendMidi(off(60)));
  CHECK(rig.master->sendMidi(Master::Midi{0xB0, 3, 74, 90}));
  rig.run(0.05, false);
  CHECK(rig.slave.midi.size() == 4);
  if (rig.slave.midi.size() == 4) {
    CHECK(rig.slave.midi[0].data1 == 60 && rig.slave.midi[0].type == 0x90);
    CHECK(rig.slave.midi[1].data1 == 64);
    CHECK(rig.slave.midi[2].type == 0x80 && rig.slave.midi[2].data1 == 60);
    CHECK(rig.slave.midi[3].type == 0xB0 && rig.slave.midi[3].channel == 3 && rig.slave.midi[3].data2 == 90);
    // Sent on the next poll, not at the 10 ms idle step.
    CHECK(rig.slave.midiAt[0] - sentAt < 0.002);
  }
  CHECK(rig.master->midiAcked() == 4 && rig.master->midiDropped() == 0);

  // A burst bigger than one batch: all arrive, in order, batches <= 256 B.
  rig.slave.midi.clear();
  for (int i = 0; i < 200; ++i) CHECK(rig.master->sendMidi(i % 2 ? off(uint8_t(i / 2)) : on(uint8_t(i / 2))));
  rig.run(0.2);
  CHECK(rig.slave.midi.size() == 200);
  bool ordered = rig.slave.midi.size() == 200;
  for (size_t i = 0; ordered && i < 200; ++i) ordered = rig.slave.midi[i].data1 == i / 2;
  CHECK(ordered);
  CHECK(rig.slave.batchMaxBytes <= 256);
  CHECK(rig.master->stats().holdDrops == 0);  // audio kept flowing alongside
}

void testMidiDroppedWhileUnlinked() {
  Rig rig;
  CHECK(rig.master->sendMidi(on(60)));  // before any handshake
  rig.run(0.2);
  CHECK(rig.master->linked());
  CHECK(rig.slave.midi.empty());
  CHECK(rig.master->midiDropped() == 1);
}

void testMidiBusy() {
  Rig rig;
  rig.run(0.2);
  rig.slave.busyMidiOnce = true;  // the Teensy's MIDI queue is full once
  CHECK(rig.master->sendMidi(on(60)));
  CHECK(rig.master->sendMidi(off(62)));
  CHECK(rig.master->sendMidi(Master::Midi{0x90, 0, 64, 0}));  // note-on with velocity 0 is an off
  rig.run(0.05);
  CHECK(rig.slave.midi.size() == 2);  // only the offs came back
  if (rig.slave.midi.size() == 2) {
    CHECK(rig.slave.midi[0].data1 == 62);
    CHECK(rig.slave.midi[1].data1 == 64);
  }
  CHECK(rig.master->midiDropped() == 1);  // the note-on
}

void testMidiInvalidAndQueue() {
  LoopbackLink link;
  std::vector<int16_t> hold(2 * 64);
  Master::Config cfg;
  cfg.hold = hold.data();
  cfg.holdFrames = 64;
  Master m(link.master(), cfg);
  CHECK(!m.sendMidi(Master::Midi{0x70, 0, 60, 100}));
  CHECK(!m.sendMidi(Master::Midi{0x91, 0, 60, 100}));
  CHECK(!m.sendMidi(Master::Midi{0x90, 16, 60, 100}));
  CHECK(!m.sendMidi(Master::Midi{0x90, 0, 128, 100}));
  CHECK(!m.sendMidi(Master::Midi{0xF0, 0, 0, 0}));
  int accepted = 0;
  for (int i = 0; i < 300; ++i) accepted += m.sendMidi(on(60)) ? 1 : 0;
  CHECK(accepted == 256);
}

// ---- link.test

void testPrbs() {
  uint8_t body[200];
  msg::encodeLinkTest(42, body, sizeof(body));
  Message m;
  m.type = msg::kLinkTest;
  m.n = sizeof(body);
  m.body = body;
  uint32_t c = 0;
  CHECK(msg::checkLinkTest(m, c) && c == 42);
  body[150] ^= 0x01;
  CHECK(!msg::checkLinkTest(m, c));
  body[150] ^= 0x01;
  putU32(body, 43);  // counter doesn't match its fill
  CHECK(!msg::checkLinkTest(m, c));
  // Different counters give different fills.
  uint8_t a[64], b[64];
  msg::testFill(1, a, sizeof(a));
  msg::testFill(2, b, sizeof(b));
  CHECK(std::memcmp(a, b, sizeof(a)) != 0);

  msg::LinkTestCounters k;
  k.received(true, 5);
  k.received(true, 6);
  k.received(true, 9);   // 7, 8 missed
  k.received(true, 9);   // duplicate
  k.received(false, 0);  // pattern error
  CHECK(k.ok == 4 && k.missed == 2 && k.duplicates == 1 && k.patternErrors == 1 && k.lastCounter == 9);

  // A gap after CRC errors: those frames arrived (corrupt), so not missed.
  msg::LinkTestCounters g;
  g.received(true, 1);
  g.crcErrors += 2;        // two corrupt frames...
  g.received(true, 5);     // ...then a gap of 3: 2 explained, 1 never arrived
  CHECK(g.missed == 1);
  g.received(true, 6);
  CHECK(g.missed == 1);

  // The PASS rule.
  msg::LinkTestCounters p;
  p.ok = 99;
  CHECK(msg::linkTestPass(p, 100));
  p.duplicates = 3;
  CHECK(msg::linkTestPass(p, 100));  // duplicates aren't judged
  p.ok = 90;
  CHECK(!msg::linkTestPass(p, 100)); // under 95%
  p.ok = 99;
  p.missed = 1;
  CHECK(!msg::linkTestPass(p, 100));
  p.missed = 0;
  p.crcErrors = 1;
  CHECK(!msg::linkTestPass(p, 100));
  CHECK(!msg::linkTestPass(msg::LinkTestCounters(), 0));  // nothing sent: no pass
}

// A link-test slave over LoopbackLink: poll, count, reply (arm after poll).
struct TestSlave {
  explicit TestSlave(LoopbackLink& l) : link(l) {}
  LoopbackLink& link;
  LinkTestResponder lt;
  uint8_t reply[kTransferSize] = {};
  uint16_t seq = 0;
  void arm() {
    uint8_t pl[kMaxPayload];
    MessageWriter w(pl);
    if (lt.active()) lt.addReply(w);
    Header h;
    h.seq = seq++;
    h.len = static_cast<uint16_t>(w.size());
    encodeTransfer(h, pl, reply);
    link.slave().arm(reply);
  }
  void service() {
    uint8_t rx[kTransferSize];
    if (!link.slave().poll(rx)) return;
    Header h;
    const uint8_t* p = nullptr;
    lt.received(decode(rx, sizeof(rx), h, p), h, p);
    arm();
  }
};

struct LinkFaults {
  uint32_t corruptMS = 0xFFFFFFFF, corruptSM = 0xFFFFFFFF, dropMS = 0xFFFFFFFF;
};
bool linkFault(LoopbackLink::Dir d, uint8_t* buf, size_t, uint32_t k, void* ctx) {
  auto* f = static_cast<LinkFaults*>(ctx);
  if (d == LoopbackLink::Dir::MasterToSlave && k == f->dropMS) return false;
  if (d == LoopbackLink::Dir::MasterToSlave && k == f->corruptMS) buf[500] ^= 0x10;  // inside the fill
  if (d == LoopbackLink::Dir::SlaveToMaster && k == f->corruptSM) buf[700] ^= 0x10;
  return true;
}

void testLinkTestClean() {
  LoopbackLink link;
  TestSlave slave(link);
  slave.arm();
  std::vector<int16_t> hold(2 * 64);
  Master::Config cfg;
  cfg.hold = hold.data();
  cfg.holdFrames = 64;
  cfg.linkTest = true;
  Master m(link.master(), cfg);
  for (int i = 0; i < 200; ++i) {
    CHECK(m.poll(i * 0.001) == Master::Result::Transferred);
    slave.service();
  }
  CHECK(m.linkTestSent() == 200);
  CHECK(!m.linked());  // no handshake in test mode
  const msg::LinkTestCounters& rx = m.linkTestReceived();
  CHECK(rx.ok == 199);  // the first reply predates test mode (one-transfer lag)
  CHECK(rx.crcErrors == 0 && rx.patternErrors == 0 && rx.missed == 0 && rx.duplicates == 0);
  const msg::LinkTestCounters* rep = m.linkTestReport();
  CHECK(rep && rep->ok == 199 && rep->crcErrors == 0 && rep->patternErrors == 0 && rep->missed == 0);
  CHECK(slave.lt.counters().ok == 200);

  // A step reset clears ours and the stored report; the slave runs on.
  m.resetLinkTest();
  CHECK(m.linkTestSent() == 0 && m.linkTestReceived().ok == 0 && m.linkTestReport() == nullptr);
  m.poll(1.0);
  slave.service();
  CHECK(m.linkTestReport() && m.linkTestReport()->ok == 200);
}

void testLinkTestFaults() {
  LoopbackLink link;
  LinkFaults f;
  f.corruptMS = 50;   // master's frame 50 arrives with a bad CRC
  f.corruptSM = 80;   // slave's reply in transfer 80 arrives bad
  f.dropMS = 120;     // transfer 120 never reaches the slave (zeros)
  link.setFault(linkFault, &f);
  TestSlave slave(link);
  slave.arm();
  std::vector<int16_t> hold(2 * 64);
  Master::Config cfg;
  cfg.hold = hold.data();
  cfg.holdFrames = 64;
  cfg.linkTest = true;
  Master m(link.master(), cfg);
  for (int i = 0; i < 200; ++i) {
    m.poll(i * 0.001);
    slave.service();
  }
  const msg::LinkTestCounters& sl = slave.lt.counters();
  CHECK(sl.crcErrors == 2);  // frame 50 corrupt, frame 120 zeros
  CHECK(sl.missed == 0);     // both gaps are explained by those CRC errors
  CHECK(sl.ok == 198);
  CHECK(sl.patternErrors == 0);
  const msg::LinkTestCounters& rx = m.linkTestReceived();
  CHECK(rx.crcErrors == 1);  // reply 80
  CHECK(rx.missed == 0);     // its gap is explained by the CRC error
  CHECK(rx.ok == 198);       // 199 test replies (the first predates test mode), minus corrupt reply 80
  CHECK(m.linkTestReport() && m.linkTestReport()->crcErrors == 2);
}

void testLinkTestExitOnHello() {
  LinkTestResponder lt;
  uint8_t pl[kMaxPayload];
  MessageWriter w(pl);
  msg::encodeLinkTest(0, w.reserve(msg::kLinkTest, 100), 100);
  Header h;
  h.len = static_cast<uint16_t>(w.size());
  lt.received(DecodeError::None, h, pl);
  CHECK(lt.active());
  lt.received(DecodeError::BadCrc, h, nullptr);
  CHECK(lt.counters().crcErrors == 1);
  lt.exit();
  CHECK(!lt.active());
  lt.received(DecodeError::BadCrc, h, nullptr);  // outside test mode: not counted
  CHECK(lt.counters().crcErrors == 1);
}

void testNoPeer() {
  // Nothing armed: every transfer fails (READY timeout), nothing breaks.
  LoopbackLink link;
  std::vector<int16_t> hold(2 * 64);
  Master::Config cfg;
  cfg.hold = hold.data();
  cfg.holdFrames = 64;
  Master m(link.master(), cfg);
  int16_t f[2] = {0, 0};
  for (int i = 0; i < 200; ++i) m.pushAudio(f, 1);
  CHECK(m.held() == 64);
  CHECK(m.stats().holdDrops == 136);  // drop oldest when full
  CHECK(m.poll(0.0) == Master::Result::Failed);
  CHECK(m.poll(0.02) == Master::Result::Failed);
  CHECK(m.stats().timeouts == 2);
  CHECK(!m.linked());
}
}  // namespace

int main() {
  testHandshakeAndBatch();
  testStreamsAndCredit();
  testStaleReplies();
  testVersionMismatch();
  testPeerReportsMismatch();
  testSilenceRehandshake();
  testPeerReset();
  testStaleHelloIsNotReset();
  testVersionRecovery();
  testSettingsText();
  testSettingsSent();
  testSettingsResentAfterReset();
  testSettingsBusy();
  testArpSettingText();
  testSettingsQueueAndInvalid();
  testMidiSent();
  testMidiDroppedWhileUnlinked();
  testMidiBusy();
  testMidiInvalidAndQueue();
  testPrbs();
  testLinkTestClean();
  testLinkTestFaults();
  testLinkTestExitOnHello();
  testNoPeer();
  if (failures) {
    std::fprintf(stderr, "master_test: %d of %d checks failed\n", failures, checks);
    return 1;
  }
  std::fprintf(stderr, "master_test: all %d checks passed\n", checks);
  return 0;
}
