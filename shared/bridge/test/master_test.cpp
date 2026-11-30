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
  LoopbackLink& link;
  uint8_t version = kVersion;
  uint16_t credit = 16384;
  bool silent = false;       // stop re-arming (no replies at all)
  bool repeatReply = false;  // send the previous reply again (backstop)
  bool sayHelloNext = false; // peer reset: hello without being asked

  uint16_t seq = 0, lastAccepted = 0;
  uint32_t frames = 0, audioFrames = 0, maxAudioInFrame = 0, streamStarts = 0, dupBatches = 0;
  uint32_t errorsVersion = 0;
  uint8_t reply[kTransferSize] = {};

  void build(bool hello) {
    uint8_t pl[kMaxPayload];
    MessageWriter w(pl);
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
      while (r.next(m)) {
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
    }
    if (silent) return;
    if (!repeatReply) build(hello);  // else: arm the same bytes again
    link.slave().arm(reply);
  }
};

struct Rig {
  LoopbackLink link;
  Slave slave{link, kVersion};
  std::vector<int16_t> hold = std::vector<int16_t>(2 * 8192);
  Master::Config cfg;
  Master* master = nullptr;
  double t = 0;

  Rig() {
    cfg.hold = hold.data();
    cfg.holdFrames = 8192;
    cfg.build = "test";
    master = new Master(link.master(), cfg);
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
  CHECK(sl.missed == 2);     // their counters are gaps
  CHECK(sl.ok == 198);
  CHECK(sl.patternErrors == 0);
  const msg::LinkTestCounters& rx = m.linkTestReceived();
  CHECK(rx.crcErrors == 1);  // reply 80
  CHECK(rx.missed == 1);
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
