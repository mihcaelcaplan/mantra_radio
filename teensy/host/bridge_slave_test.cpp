// Host tests for the Teensy bridge dispatcher (lib/bridge_slave) over
// shared/bridge's LoopbackLink. The test plays the ESP32 master by hand,
// frame by frame, so each protocol rule in docs/bridge/ is checked directly.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "bridge/loopback.h"
#include "bridge/packer.h"
#include "bridge/protocol.h"
#include "bridge_slave.h"

using namespace bridge;

namespace {
int failures = 0;
#define CHECK(cond)                                                        \
  do {                                                                     \
    if (!(cond)) {                                                         \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      failures++;                                                          \
    }                                                                      \
  } while (0)

struct TestPlatform : BridgePlatform {
  uint32_t now = 0;
  int locks = 0, depth = 0;
  void lockAudio() override { ++locks, ++depth; }
  void unlockAudio() override { --depth; }
  uint32_t millis() override { return now; }
  float cpuPercent() override { return 12.5f; }
  uint64_t clock = 0;
  size_t fifoAtClock = 0;
  Engine* engine = nullptr;
  void simClock(uint64_t t) override {
    clock = t;
    fifoAtClock = engine ? engine->fifo().size() : 0;
  }
};

// What the master saw in one reply.
struct Reply {
  bool ok = false;
  Header h;
  std::vector<Message> msgs;
  std::vector<uint8_t> bytes;  // keeps msgs' bodies alive
  bool has(uint8_t type) const {
    for (auto& m : msgs)
      if (m.type == type) return true;
    return false;
  }
  const Message* find(uint8_t type) const {
    for (auto& m : msgs)
      if (m.type == type) return &m;
    return nullptr;
  }
};

// Everything under test, fresh per case.
struct Rig {
  LoopbackLink link;
  Engine engine;
  SynthSource synth;
  TestPlatform platform;
  BridgeSlave slave{link.slave(), engine, synth, platform, "test"};
  uint16_t seq = 0, rseq = 0, rack = 0;
  Rig() {
    engine.setSynth(&synth);
    platform.engine = &engine;
  }

  // One transfer: the master sends `payload` (len bytes), the slave services
  // it. Returns the reply the master got (armed before this transfer).
  Reply transfer(const uint8_t* payload, size_t len, bool reliable = false, uint8_t version = kVersion) {
    Header h;
    h.version = version;
    h.flags = reliable ? kFlagReliable : 0;
    h.seq = seq++;
    h.rseq = rseq;
    h.rack = rack;
    h.len = static_cast<uint16_t>(len);
    uint8_t tx[kTransferSize], rx[kTransferSize];
    CHECK(encodeTransfer(h, payload, tx));
    Reply r;
    if (!link.master().transfer(tx, rx, 10)) return r;
    CHECK(slave.service());  // the slave answers in loop()
    r.bytes.assign(rx, rx + kTransferSize);
    const uint8_t* p;
    r.ok = decode(r.bytes.data(), kTransferSize, r.h, p) == DecodeError::None;
    if (r.ok) {
      MessageReader rd(p, r.h.len);
      Message m;
      while (rd.next(m)) r.msgs.push_back(m);
      rack = r.h.flags & kFlagReliable ? r.h.rseq : rack;  // ack the slave's batch
    }
    return r;
  }
  Reply empty() { return transfer(nullptr, 0); }

  // A reliable batch with the next rseq (or `again` to resend the last).
  Reply batch(const uint8_t* payload, size_t len, bool again = false) {
    if (!again) rseq = nextRseq(rseq);
    return transfer(payload, len, true);
  }

  void handshake() {
    uint8_t p[kMaxPayload];
    MessageWriter w(p);
    msg::Hello hello;
    uint8_t* b = w.reserve(msg::kHello, msg::kHelloSize);
    msg::encode(hello, b);
    transfer(p, w.size());
    rseq = 0;
    rack = 0;
    CHECK(slave.linked());
  }

  void render(int blocks) {
    int16_t l[Engine::kBlock], r[Engine::kBlock];
    for (int i = 0; i < blocks; ++i) engine.render(l, r);
  }
};

// Message builders.
struct Payload {
  uint8_t buf[kMaxPayload];
  MessageWriter w{buf};
  Payload& param(uint8_t type, uint8_t id, float a = 0, float b = 0, float c = 0, float d = 0) {
    msg::Param p;
    p.id = id;
    p.v[0] = a, p.v[1] = b, p.v[2] = c, p.v[3] = d;
    msg::encode(p, w.reserve(type, msg::kParamSize));
    return *this;
  }
  Payload& u8(uint8_t type, uint8_t v) {
    w.add(type, &v, 1);
    return *this;
  }
  Payload& f32(uint8_t type, float a) {
    uint8_t b[4];
    msg::putF32(b, a);
    w.add(type, b, 4);
    return *this;
  }
  Payload& midi(std::initializer_list<midi::Event> events) {
    uint8_t* b = w.reserve(msg::kMidiEvent, static_cast<uint16_t>(4 + 4 * events.size()));
    b[0] = static_cast<uint8_t>(events.size());
    uint8_t* e = b + 4;
    for (auto& ev : events) {
      e[0] = static_cast<uint8_t>(ev.type), e[1] = ev.channel, e[2] = ev.data1, e[3] = ev.data2;
      e += 4;
    }
    return *this;
  }
  Payload& empty(uint8_t type) {
    w.add(type, nullptr, 0);
    return *this;
  }
  const uint8_t* data() const { return buf; }
  size_t size() const { return w.size(); }
};

std::vector<msg::Hello> hellos(const Reply& r) {
  std::vector<msg::Hello> out;
  for (auto& m : r.msgs)
    if (m.type == msg::kHello) {
      msg::Hello h;
      if (msg::decode(m, h)) out.push_back(h);
    }
  return out;
}

void testHandshake() {
  static Rig rig;
  rig.slave.begin();
  CHECK(rig.link.ready());  // setup() armed the first reply
  Reply r = rig.empty();
  CHECK(r.ok && r.has(msg::kHello));  // before the handshake: hello every time
  CHECK(!rig.slave.linked());
  // Audio before the handshake is ignored.
  int16_t audio[8] = {};
  uint8_t p[kMaxPayload];
  FramePacker pack(p);
  pack.addAudio(audio, 4);
  rig.transfer(p, pack.size());
  CHECK(rig.engine.fifo().size() == 0);

  rig.handshake();
  r = rig.empty();  // the reply to the master's hello
  auto h = hellos(r);
  CHECK(h.size() == 1);
  if (!h.empty()) {
    CHECK(h[0].caps == (msg::kCapStream | msg::kCapSynth | msg::kCapFx));
    CHECK(std::strcmp(h[0].build, "test") == 0);
    CHECK(h[0].maxPayload == kMaxPayload);
  }
  r = rig.empty();
  CHECK(!r.has(msg::kHello));  // once linked, only in answer to a hello
}

void testAudioAndCredit() {
  static Rig rig;
  rig.slave.begin();
  rig.handshake();
  int16_t audio[2 * kMaxAudioFrames];
  for (size_t i = 0; i < kMaxAudioFrames; ++i) audio[2 * i] = static_cast<int16_t>(i), audio[2 * i + 1] = -1;
  uint8_t p[kMaxPayload];
  FramePacker pack(p);
  CHECK(pack.addAudio(audio, kMaxAudioFrames) == kMaxAudioFrames);
  rig.transfer(p, pack.size());
  CHECK(rig.engine.fifo().size() == kMaxAudioFrames);
  Frame f[3];
  rig.engine.fifo().pop(f, 3);
  CHECK(f[2].l == 2 && f[2].r == -1);
  Reply r = rig.empty();  // armed right after the audio arrived, before the pop
  CHECK(r.h.credit == Engine::kFifoFrames - kMaxAudioFrames);
  r = rig.empty();
  CHECK(r.h.credit == Engine::kFifoFrames - (kMaxAudioFrames - 3));
  CHECK(rig.slave.stats().audioFrames == kMaxAudioFrames);
}

void testReliableBatches() {
  static Rig rig;
  rig.slave.begin();
  rig.handshake();
  Payload a;
  a.u8(msg::kEngineSource, msg::kSrcSynth).f32(msg::kEngineGain, 0.25f);
  rig.batch(a.data(), a.size());
  CHECK(rig.engine.source() == Engine::Source::Synth);
  CHECK(std::fabs(rig.engine.gain() - 0.25f) < 1e-6f);
  CHECK(rig.platform.locks >= 2 && rig.platform.depth == 0);  // Engine setters locked
  Reply r = rig.empty();
  CHECK(r.h.rack == 1);

  // The same batch again (our ack was lost): its R messages are skipped.
  Payload b;
  b.u8(msg::kEngineSource, msg::kSrcTone);
  rig.batch(b.data(), b.size(), /*again=*/true);
  CHECK(rig.engine.source() == Engine::Source::Synth);
  CHECK(rig.slave.stats().duplicates == 1);

  // R messages in a frame without RELIABLE are ignored.
  rig.transfer(b.data(), b.size(), false);
  CHECK(rig.engine.source() == Engine::Source::Synth);

  // The next batch applies.
  rig.batch(b.data(), b.size());
  CHECK(rig.engine.source() == Engine::Source::Tone);

  // A batch from nowhere (the master reset): ask for a new handshake.
  rig.rseq = 40;
  rig.transfer(b.data(), b.size(), true);
  CHECK(rig.slave.stats().resets == 1);
  CHECK(!rig.slave.linked());
  CHECK(rig.empty().has(msg::kHello));
}

void testSettingsAndErrors() {
  static Rig rig;
  rig.slave.begin();
  rig.handshake();
  Payload p;
  p.param(msg::kSynthParam, msg::kSynthAdsr, 0.01f, 0.2f, 0.5f, 0.3f)
      .param(msg::kFxParam, msg::kFxReverb, 0.5f, 0.3f)
      .param(msg::kSynthParam, 99)                // unknown id
      .param(msg::kFxParam, msg::kFxTempo, NAN);  // not a number
  rig.batch(p.data(), p.size());
  CHECK(rig.synth.settings().size() == 2);
  Reply r = rig.empty();
  CHECK(r.h.flags & kFlagReliable);  // our batch of link.error
  CHECK(r.h.rseq == 1);
  int errors = 0;
  for (auto& m : r.msgs)
    if (m.type == msg::kError) {
      ++errors;
      CHECK(m.body[0] == msg::kErrBadMessage);
      CHECK(getU16(m.body + 2) == 1);  // names the master's batch
    }
  CHECK(errors == 2);
  CHECK(rig.slave.stats().badMessages == 2);
  // The master acked it (rack = 1 in its next frame): the batch is done.
  rig.empty();
  r = rig.empty();
  CHECK(!(r.h.flags & kFlagReliable));
  CHECK(!r.has(msg::kError));

  // Busy: a full settings queue drops the message and says so.
  while (rig.synth.setTempo(120)) {}
  Payload q;
  q.param(msg::kFxParam, msg::kFxTempo, 100);
  rig.batch(q.data(), q.size());
  r = rig.empty();
  const Message* e = r.find(msg::kError);
  CHECK(e && e->body[0] == msg::kErrBusy && e->body[1] == msg::kFxParam);
  CHECK(rig.slave.stats().busy == 1);

  // Many bad messages in one batch: our error batch is capped, so the
  // telemetry still fits in the reply.
  rig.platform.now += 1000;  // stats due
  Payload many;
  for (int i = 0; i < 40; ++i) many.param(msg::kSynthParam, 200);
  rig.batch(many.data(), many.size());
  r = rig.empty();
  int n = 0;
  for (auto& m : r.msgs) n += m.type == msg::kError;
  CHECK(n == static_cast<int>(BridgeSlave::kMaxErrorBatch / 8));
  CHECK(r.has(msg::kEngineStats) && r.has(msg::kSynthStatus));
  CHECK(rig.slave.stats().errorsDropped == 40 - BridgeSlave::kMaxErrorBatch / 8);
}

void testMidi() {
  static Rig rig;
  rig.slave.begin();
  rig.handshake();
  rig.engine.setSource(Engine::Source::Synth);
  Payload p;
  p.midi({midi::Event::noteOn(0, 60, 100), midi::Event::noteOn(0, 64, 100)});
  rig.batch(p.data(), p.size());
  CHECK(rig.synth.queue().size() == 2);
  rig.render(10);
  CHECK(rig.synth.synth().notesPlaying() == 2);
  CHECK(rig.slave.stats().midiEvents == 2);

  // All or nothing: with room for only one, neither is posted.
  while (rig.synth.queue().size() < SynthSource::Queue::kCapacity - 1) rig.synth.post(midi::Event::cc(0, 1, 0));
  Payload q;
  q.midi({midi::Event::noteOff(0, 60), midi::Event::noteOff(0, 64)});
  rig.batch(q.data(), q.size());
  CHECK(rig.synth.queue().size() == SynthSource::Queue::kCapacity - 1);
  Reply r = rig.empty();
  const Message* e = r.find(msg::kError);
  CHECK(e && e->body[0] == msg::kErrBusy && e->body[1] == msg::kMidiEvent);

  // A bad event (status 0x85 is not a type) rejects the whole message.
  rig.render(20);  // drain
  Payload bad;
  bad.midi({midi::Event::noteOff(0, 60), {static_cast<midi::Type>(0x85), 0, 1, 1, midi::Source::Local}});
  rig.batch(bad.data(), bad.size());
  CHECK(rig.synth.queue().size() == 0);
}

// synth.param 12/13: the arpeggiator, played by bridge MIDI.
void testArp() {
  static Rig rig;
  rig.slave.begin();
  rig.handshake();
  rig.engine.setSource(Engine::Source::Synth);
  Payload p;
  p.param(msg::kSynthParam, msg::kSynthArp, msg::kArpUp, 1, 2, 0.5f)
      .param(msg::kSynthParam, msg::kSynthArpLatch, 1)
      .param(msg::kSynthParam, msg::kSynthArp, 7, 1, 1, 0.5f);  // no mode 7
  rig.batch(p.data(), p.size());
  CHECK(rig.synth.settings().size() == 2);
  CHECK(rig.slave.stats().badMessages == 1);
  rig.empty();
  Payload n;
  n.midi({midi::Event::noteOn(0, 60, 100), midi::Event::noteOn(0, 64, 100), midi::Event::noteOff(0, 60),
          midi::Event::noteOff(0, 64)});
  rig.batch(n.data(), n.size());
  rig.render(200);  // ~0.6 s: latched, still stepping
  CHECK(rig.synth.synth().notesPlaying() >= 1);
  Payload off;
  off.param(msg::kSynthParam, msg::kSynthArp, -1);
  rig.batch(off.data(), off.size());
  rig.render(1500);  // ~4.4 s: released and faded
  CHECK(rig.synth.synth().notesPlaying() == 0);
}

void testStreamControl() {
  static Rig rig;
  rig.slave.begin();
  rig.handshake();
  rig.engine.setSource(Engine::Source::Synth);
  Payload start, stop, flush;
  start.u8(msg::kStreamControl, msg::kStreamStart);
  stop.u8(msg::kStreamControl, msg::kStreamStop);
  flush.u8(msg::kStreamControl, msg::kStreamFlush);
  rig.batch(start.data(), start.size());
  CHECK(rig.engine.source() == Engine::Source::Stream);
  Frame f[300] = {};
  rig.engine.fifo().push(f, 300);
  rig.batch(flush.data(), flush.size());
  rig.render(1);
  CHECK(rig.engine.fifo().size() == 0);
  CHECK(rig.engine.buffering());

  // The packing rule puts a track skip in one frame: [batch: flush][audio:
  // new track]. The new track's audio must survive the flush.
  rig.engine.fifo().push(f, 300);
  {
    uint8_t p[kMaxPayload];
    FramePacker pack(p);
    CHECK(pack.addBatch(flush.data(), flush.size()));
    int16_t audio[2 * 100];
    for (int i = 0; i < 200; ++i) audio[i] = 7;
    CHECK(pack.addAudio(audio, 100) == 100);
    rig.rseq = nextRseq(rig.rseq);
    rig.transfer(p, pack.size(), true);
  }
  rig.render(1);
  CHECK(rig.engine.fifo().size() == 100);
  rig.batch(stop.data(), stop.size());
  CHECK(rig.engine.source() == Engine::Source::Synth);  // restored

  // While streaming, synth settings and MIDI still drain (nothing backs up
  // into Busy), and note-ons are dropped rather than left to sound later.
  rig.batch(start.data(), start.size());
  for (int i = 0; i < 40; ++i) {
    Payload p;
    p.param(msg::kFxParam, msg::kFxTempo, 100).midi({midi::Event::noteOn(0, 60, 100)});
    rig.batch(p.data(), p.size());
    rig.render(1);
  }
  CHECK(rig.slave.stats().busy == 0);
  CHECK(rig.synth.settings().size() == 0 && rig.synth.queue().size() == 0);
  rig.batch(stop.data(), stop.size());
  rig.render(5);
  CHECK(rig.synth.synth().notesPlaying() == 0);
}

void testTelemetry() {
  static Rig rig;
  rig.slave.begin();
  rig.handshake();
  rig.empty();
  rig.platform.now += 50;
  Reply r = rig.empty();
  CHECK(!r.has(msg::kEngineStats));  // not due yet
  Payload req;
  req.empty(msg::kStatusRequest);
  rig.transfer(req.data(), req.size());
  r = rig.empty();
  const Message* es = r.find(msg::kEngineStats);
  const Message* ss = r.find(msg::kSynthStatus);
  CHECK(es && ss);
  if (es && ss) {
    msg::EngineStats e;
    msg::SynthStatus s;
    CHECK(msg::decode(*es, e) && msg::decode(*ss, s));
    CHECK(e.cpuX100 == 1250);
    CHECK(e.source == msg::kSrcTone);  // Engine's default source
    CHECK(s.effectsOk == 1);
  }
  rig.platform.now += BridgeSlave::kStatsPeriodMs;
  rig.empty();
  CHECK(rig.empty().has(msg::kEngineStats));  // every 100 ms
}

// Corrupts the master's frame on chosen transfers.
bool corrupt(LoopbackLink::Dir dir, uint8_t* buf, size_t, uint32_t n, void* ctx) {
  if (dir == LoopbackLink::Dir::MasterToSlave && n == *static_cast<uint32_t*>(ctx)) buf[20] ^= 0xFF;
  return true;
}

void testBadFramesAndVersion() {
  static Rig rig;
  rig.slave.begin();
  rig.handshake();
  static uint32_t which;
  which = rig.link.stats().transfers;  // the next one
  rig.link.setFault(corrupt, &which);
  Payload b;
  b.u8(msg::kEngineSource, msg::kSrcSilence);
  rig.batch(b.data(), b.size());  // garbled: not applied, but answered
  CHECK(rig.slave.stats().badFrames == 1);
  CHECK(rig.engine.source() != Engine::Source::Silence);
  CHECK(rig.link.ready());  // re-armed
  rig.batch(b.data(), b.size(), /*again=*/true);  // the master resends it
  CHECK(rig.engine.source() == Engine::Source::Silence);
  rig.link.setFault(nullptr, nullptr);

  // Another major version: dropped, and link.error 1 comes back.
  rig.transfer(b.data(), b.size(), false, kVersion + 1);
  Reply r = rig.empty();
  const Message* e = r.find(msg::kError);
  CHECK(e && e->body[0] == msg::kErrVersion && e->body[1] == kVersion);
  CHECK(!(r.h.flags & kFlagReliable));  // code 1 is unreliable

  // The master's own link.error 1 travels outside batches: counted, not skipped.
  const uint32_t before = rig.slave.stats().versionErrors;
  uint8_t eb[4];
  msg::encodeError(msg::kErrVersion, 2, 0, eb);
  uint8_t p[kMaxPayload];
  MessageWriter w(p);
  w.add(msg::kError, eb, 4);
  rig.transfer(p, w.size(), false);
  CHECK(rig.slave.stats().versionErrors == before + 1);
}

void testLinkTest() {
  // Bench bring-up: link.test frames from the master, no handshake needed.
  static Rig rig;
  rig.slave.begin();
  static uint32_t which = UINT32_MAX;
  rig.link.setFault(corrupt, &which);
  auto send = [&](uint32_t counter) {
    uint8_t p[kMaxPayload];
    MessageWriter w(p);
    const size_t n = w.maxBody();
    msg::encodeLinkTest(counter, w.reserve(msg::kLinkTest, static_cast<uint16_t>(n)), n);
    return rig.transfer(p, w.size());
  };
  send(0);
  CHECK(rig.slave.linkTestActive());
  Reply r = send(1);  // answers the first test frame
  CHECK(r.msgs.size() == 2);
  if (r.msgs.size() == 2) {
    CHECK(r.msgs[0].type == msg::kLinkTestReport);
    CHECK(r.msgs[1].type == msg::kLinkTest);
    CHECK(r.msgs[1].n == kMaxPayload - 4 - msg::kLinkTestReportSize - 4);  // full width: 972
    uint32_t c;
    CHECK(msg::checkLinkTest(r.msgs[1], c));
    msg::LinkTestCounters k;
    CHECK(msg::decode(r.msgs[0], k) && k.ok == 1);
  }
  which = rig.link.stats().transfers;  // garble the next one
  send(2);
  send(4);  // 3 never sent: missed
  const auto& k = rig.slave.linkTest();
  CHECK(k.ok == 3 && k.crcErrors == 1 && k.missed >= 1);
  rig.link.setFault(nullptr, nullptr);

  // A hello ends the test and starts the normal handshake.
  rig.handshake();
  CHECK(!rig.slave.linkTestActive());
  r = rig.empty();
  CHECK(r.has(msg::kHello) && !r.has(msg::kLinkTestReport));
}

void testSimClock() {
  // Host sims: sim.clock reaches the platform before the frame's audio.
  static Rig rig;
  rig.slave.begin();
  rig.handshake();
  uint8_t p[kMaxPayload];
  FramePacker pack(p);
  msg::encodeClock(123456, pack.writer().reserve(msg::kSimClock, msg::kSimClockSize));
  int16_t audio[2 * 50] = {};
  CHECK(pack.addAudio(audio, 50) == 50);
  rig.transfer(p, pack.size());
  CHECK(rig.platform.clock == 123456);
  CHECK(rig.platform.fifoAtClock == 0);  // called before the audio went in
  CHECK(rig.engine.fifo().size() == 50);
}

void testVoice() {
  static Rig rig;
  rig.slave.begin();
  rig.handshake();
  uint8_t body[4 + 155] = {msg::kVoiceVced};
  for (int i = 0; i < 155; ++i) body[4 + i] = 50;  // any in-range bytes
  body[4 + 134] = 4;
  body[4 + 144] = 24;
  uint8_t p[kMaxPayload];
  MessageWriter w(p);
  w.add(msg::kSynthVoice, body, sizeof(body));
  rig.batch(p, w.size());
  CHECK(!rig.synth.postVoice(body + 4, false));  // still waiting for the audio context
  rig.render(1);
  CHECK(rig.synth.postVoice(body + 4, false));  // picked up
  rig.render(1);
}
}  // namespace

int main() {
  testHandshake();
  testAudioAndCredit();
  testReliableBatches();
  testSettingsAndErrors();
  testMidi();
  testArp();
  testStreamControl();
  testTelemetry();
  testBadFramesAndVersion();
  testVoice();
  testSimClock();
  testLinkTest();
  if (failures) return 1;
  std::fprintf(stderr, "bridge_slave_test: all passed\n");
  return 0;
}
