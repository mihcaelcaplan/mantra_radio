// Unit tests for the bridge core: CRC, framing, messages, packing, stream
// parser, loopback. Run with `make test` (ASan + UBSan).
#include <cstdio>
#include <cstring>
#include <vector>

#include "bridge/crc32.h"
#include "bridge/frame.h"
#include "bridge/loopback.h"
#include "bridge/message.h"
#include "bridge/packer.h"
#include "bridge/stream_parser.h"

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

// A transfer holding one frame with `len` payload bytes of a pattern.
std::vector<uint8_t> makeTransfer(const Header& h, uint8_t fill = 0xA5) {
  std::vector<uint8_t> payload(h.len, fill);
  for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<uint8_t>(fill + i);
  std::vector<uint8_t> t(kTransferSize);
  bool ok = encodeTransfer(h, payload.data(), t.data());
  CHECK(ok);
  return t;
}

Header hdr(uint16_t seq, uint16_t len) {
  Header h;
  h.flags = kFlagReliable;
  h.seq = seq;
  h.rseq = static_cast<uint16_t>(seq * 3);
  h.rack = static_cast<uint16_t>(seq * 5);
  h.credit = 4321;
  h.len = len;
  return h;
}

void testCrc() {
  const char* v = "123456789";
  CHECK(crc32(v, 9) == 0xCBF43926u);
  CHECK(crc32(nullptr, 0) == 0);
  // Incremental equals one-shot.
  CHECK(crc32(v + 4, 5, crc32(v, 4)) == 0xCBF43926u);
}

void testFrameRoundTrip() {
  for (uint16_t len : {0, 4, 520, 1000, 1004}) {
    Header h = hdr(77, len);
    auto t = makeTransfer(h);
    Header d;
    const uint8_t* p = nullptr;
    CHECK(decode(t.data(), t.size(), d, p) == DecodeError::None);
    CHECK(d.version == kVersion && d.flags == kFlagReliable && d.seq == 77);
    CHECK(d.rseq == 231 && d.rack == 385 && d.credit == 4321 && d.len == len);
    CHECK(p == t.data() + kHeaderSize);
    if (len) CHECK(p[0] == 0xA5 && p[len - 1] == static_cast<uint8_t>(0xA5 + len - 1));
    // Padding after the CRC is zero.
    for (size_t i = frameSize(len); i < kTransferSize; ++i) {
      if (t[i] != 0) { CHECK(t[i] == 0); break; }
    }
  }
  // Header layout matches the doc.
  auto t = makeTransfer(hdr(0x0102, 8));
  CHECK(t[0] == 0x4D && t[1] == 0x52 && t[2] == 1 && t[3] == 1);
  CHECK(t[4] == 0x02 && t[5] == 0x01);    // seq LE
  CHECK(t[12] == 8 && t[13] == 0);        // len LE
  CHECK(t[14] == 0 && t[15] == 0);        // reserved
  CHECK(frameSize(kMaxPayload) == kTransferSize);
  CHECK(kMaxPayload == 1004);
}

void testEncodeRejects() {
  uint8_t out[kTransferSize];
  uint8_t pl[kTransferSize] = {};
  Header h;
  h.len = 6;  // not a multiple of 4
  CHECK(encode(h, pl, out, sizeof(out)) == 0);
  h.len = 1008;  // > max
  CHECK(encode(h, pl, out, sizeof(out)) == 0);
  h.len = 8;
  CHECK(encode(h, pl, out, frameSize(8) - 1) == 0);  // no room
  CHECK(encode(h, nullptr, out, sizeof(out)) == 0);  // payload missing
  CHECK(encode(h, pl, out, frameSize(8)) == frameSize(8));

  // In place: payload built at out + kHeaderSize.
  uint8_t t[kTransferSize];
  for (int i = 0; i < 8; ++i) t[kHeaderSize + i] = static_cast<uint8_t>(i + 1);
  CHECK(encodeTransfer(h, t + kHeaderSize, t));
  Header d;
  const uint8_t* p;
  CHECK(decode(t, sizeof(t), d, p) == DecodeError::None && p[0] == 1 && p[7] == 8);
}

void testDecodeErrors() {
  auto t = makeTransfer(hdr(1, 16));
  Header d;
  const uint8_t* p;
  CHECK(decode(t.data(), 10, d, p) == DecodeError::Short);
  CHECK(decode(t.data(), frameSize(16) - 1, d, p) == DecodeError::Short);

  auto bad = t;
  bad[0] = 0x4E;
  CHECK(decode(bad.data(), bad.size(), d, p) == DecodeError::BadMagic);

  bad = t;
  putU16(bad.data() + 12, 2000);
  CHECK(decode(bad.data(), bad.size(), d, p) == DecodeError::BadLength);
  bad = t;
  putU16(bad.data() + 12, 18);  // not a multiple of 4
  CHECK(decode(bad.data(), bad.size(), d, p) == DecodeError::BadLength);

  // Every single-bit error in header, payload or CRC is caught.
  const size_t n = frameSize(16);
  int caught = 0, total = 0;
  for (size_t byte = 0; byte < n; ++byte) {
    for (int bit = 0; bit < 8; ++bit) {
      bad = t;
      bad[byte] ^= static_cast<uint8_t>(1 << bit);
      ++total;
      if (decode(bad.data(), bad.size(), d, p) != DecodeError::None) ++caught;
    }
  }
  CHECK(caught == total);
}

void testSeqHelpers() {
  CHECK(nextRseq(0) == 1);
  CHECK(nextRseq(1) == 2);
  CHECK(nextRseq(65534) == 65535);
  CHECK(nextRseq(65535) == 1);  // skips 0, "none yet"
  CHECK(seqAfter(1, 0));
  CHECK(seqAfter(0, 65535));
  CHECK(!seqAfter(5, 5));
  CHECK(!seqAfter(65535, 0));
}

void testMessages() {
  uint8_t pl[kMaxPayload];
  MessageWriter w(pl);
  const uint8_t a[3] = {1, 2, 3};
  CHECK(w.add(0x20, a, 3));
  CHECK(w.size() == 8);  // 4 header + 3 body + 1 pad
  CHECK(pl[7] == 0);     // padding zeroed
  CHECK(w.add(0x62, nullptr, 0));
  CHECK(w.size() == 12);
  CHECK(w.add(0xEE, a, 2));  // unknown type: reader still walks past it
  CHECK(w.size() % 4 == 0);

  MessageReader r(pl, w.size());
  Message m;
  CHECK(r.next(m) && m.type == 0x20 && m.n == 3 && m.body[2] == 3);
  CHECK(r.next(m) && m.type == 0x62 && m.n == 0);
  CHECK(r.next(m) && m.type == 0xEE && m.n == 2);
  CHECK(!r.next(m) && !r.malformed());

  // Fill to exactly kMaxPayload, then refuse more.
  w.clear();
  CHECK(w.reserve(0x10, static_cast<uint16_t>(kMaxPayload - kMessageHeader)) != nullptr);
  CHECK(w.size() == kMaxPayload && w.room() == 0);
  CHECK(!w.add(0x62, nullptr, 0));
  w.clear();
  CHECK(w.reserve(0x10, static_cast<uint16_t>(kMaxPayload - kMessageHeader + 1)) == nullptr);
  CHECK(w.size() == 0);

  // A header claiming more than is left is malformed.
  uint8_t broken[8] = {0x20, 0, 50, 0, 1, 2, 3, 4};
  MessageReader rb(broken, sizeof(broken));
  CHECK(!rb.next(m) && rb.malformed());
}

// A batch of `params` synth.param messages (24 bytes each).
std::vector<uint8_t> paramBatch(size_t params) {
  std::vector<uint8_t> b(kMaxPayload);
  MessageWriter w(b.data());
  uint8_t body[20] = {};
  for (size_t i = 0; i < params; ++i) {
    body[0] = static_cast<uint8_t>(i + 1);
    bool ok = w.add(0x40, body, sizeof(body));
    CHECK(ok);
  }
  b.resize(w.size());
  return b;
}

// Packs batch + audio, encodes, decodes, and checks both survive intact.
void packAndCheck(size_t params, size_t expectFrames) {
  std::vector<uint8_t> batch = paramBatch(params);
  std::vector<int16_t> audio(2 * kMaxAudioFrames);
  for (size_t i = 0; i < audio.size(); ++i) audio[i] = static_cast<int16_t>(i * 131 - 30000);

  uint8_t pl[kMaxPayload];
  FramePacker pk(pl);
  CHECK(pk.addBatch(batch.data(), batch.size()));
  CHECK(pk.audioRoom() == expectFrames);
  size_t packed = pk.addAudio(audio.data(), kMaxAudioFrames);
  CHECK(packed == expectFrames);
  CHECK(pk.size() <= kMaxPayload && pk.size() % 4 == 0);

  Header h;
  h.flags = kFlagReliable;
  h.rseq = 9;
  h.len = static_cast<uint16_t>(pk.size());
  uint8_t t[kTransferSize];
  CHECK(encodeTransfer(h, pl, t));

  Header d;
  const uint8_t* p;
  CHECK(decode(t, sizeof(t), d, p) == DecodeError::None);
  MessageReader r(p, d.len);
  Message m;
  size_t paramsSeen = 0, framesSeen = 0;
  while (r.next(m)) {
    if (m.type == 0x40) {
      CHECK(m.n == 20 && m.body[0] == paramsSeen + 1);  // batch first, in order
      CHECK(framesSeen == 0);
      ++paramsSeen;
    } else if (m.type == kMsgAudioFrames) {
      const size_t count = getU16(m.body);
      CHECK(m.n == kAudioBodyHeader + count * kBytesPerFrame);
      for (size_t i = 0; i < 2 * count; ++i) {
        if (static_cast<int16_t>(getU16(m.body + 4 + 2 * i)) != audio[i]) {
          CHECK(!"audio sample mismatch");
          break;
        }
      }
      framesSeen += count;
    }
  }
  CHECK(!r.malformed());
  CHECK(paramsSeen == params);
  CHECK(framesSeen == expectFrames);
}

void testPacking() {
  CHECK(kMaxAudioFrames == 249);
  packAndCheck(0, 249);
  packAndCheck(4, 225);   // 96-byte batch
  packAndCheck(10, 189);  // 240-byte batch, under the 256-byte streaming cap
  packAndCheck(41, 3);    // full param batch (984 B) still gets 3 frames
  CHECK(audioFramesThatFit(256) == 185);

  // A batch that fills the payload leaves no audio, and nothing is added.
  std::vector<uint8_t> full(kMaxPayload);
  {
    MessageWriter w(full.data());
    CHECK(w.reserve(0x20, static_cast<uint16_t>(kMaxPayload - kMessageHeader)) != nullptr);
  }
  uint8_t pl[kMaxPayload];
  FramePacker pk(pl);
  CHECK(pk.addBatch(full.data(), full.size()));
  CHECK(pk.audioRoom() == 0);
  int16_t s[2] = {1, 2};
  CHECK(pk.addAudio(s, 1) == 0);
  CHECK(pk.size() == kMaxPayload);

  // The batch goes first: refused once anything is in the frame, even a
  // batch that would fit.
  FramePacker pk2(pl);
  CHECK(pk2.writer().add(0x60, s, 4));
  std::vector<uint8_t> small = paramBatch(1);
  CHECK(!pk2.addBatch(small.data(), small.size()));
  CHECK(pk2.size() == 8);

  // Audio is never part of a batch.
  uint8_t withAudio[16];
  {
    MessageWriter w(withAudio, sizeof(withAudio));
    CHECK(w.add(kMsgAudioFrames, s, 4));
  }
  FramePacker pk4(pl);
  CHECK(!pk4.addBatch(withAudio, 8));

  // Malformed or unaligned batches are refused.
  uint8_t broken[8] = {0x40, 0, 50, 0, 0, 0, 0, 0};
  FramePacker pk3(pl);
  CHECK(!pk3.addBatch(broken, sizeof(broken)));
  CHECK(!pk3.addBatch(broken, 6));
  CHECK(pk3.size() == 0);
}

struct Collected {
  std::vector<Header> headers;
  std::vector<std::vector<uint8_t>> payloads;
};
void collect(const Header& h, const uint8_t* p, void* ctx) {
  auto* c = static_cast<Collected*>(ctx);
  c->headers.push_back(h);
  c->payloads.emplace_back(p, p + h.len);
}

void testStreamParser() {
  // Padded transfers back to back.
  {
    StreamParser sp;
    Collected c;
    std::vector<uint8_t> stream;
    for (uint16_t i = 0; i < 5; ++i) {
      auto t = makeTransfer(hdr(i, static_cast<uint16_t>(i * 100)));
      stream.insert(stream.end(), t.begin(), t.end());
    }
    CHECK(sp.feed(stream.data(), stream.size(), collect, &c) == 5);
    for (uint16_t i = 0; i < 5 && i < c.headers.size(); ++i) {
      CHECK(c.headers[i].seq == i && c.headers[i].len == i * 100);
    }
    CHECK(sp.stats().badCrc == 0);
  }
  // A max-size frame (exactly 1024 bytes, no padding), byte by byte.
  {
    StreamParser sp;
    auto t = makeTransfer(hdr(9, kMaxPayload));
    int got = 0;
    for (uint8_t b : t) got += sp.feed(b) ? 1 : 0;
    CHECK(got == 1 && sp.header().len == kMaxPayload);
  }
  // Garbage, good, corrupt, good: the corrupt one costs only itself.
  {
    StreamParser sp;
    Collected c;
    std::vector<uint8_t> stream = {0x00, 0x4D, 0x13, 0x52, 0x4D};  // noise incl. half magic
    auto a = makeTransfer(hdr(1, 40));
    auto b = makeTransfer(hdr(2, 40));
    b[30] ^= 0x10;  // payload bit flip
    auto e = makeTransfer(hdr(3, 40));
    for (auto* t : {&a, &b, &e}) stream.insert(stream.end(), t->begin(), t->end());
    CHECK(sp.feed(stream.data(), stream.size(), collect, &c) == 2);
    CHECK(c.headers.size() == 2 && c.headers[0].seq == 1 && c.headers[1].seq == 3);
    CHECK(sp.stats().badCrc == 1);
  }
  // A false magic with an impossible length resyncs.
  {
    StreamParser sp;
    Collected c;
    std::vector<uint8_t> stream = {0x4D, 0x52, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0, 0};
    auto a = makeTransfer(hdr(4, 8));
    stream.insert(stream.end(), a.begin(), a.end());
    CHECK(sp.feed(stream.data(), stream.size(), collect, &c) == 1);
    CHECK(sp.stats().badLength == 1);
  }
  // Resync rescans from the byte after the false magic: a valid frame hidden
  // inside a corrupt one is found.
  {
    uint8_t inner[kTransferSize];
    Header ih = hdr(42, 8);
    uint8_t ipl[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    size_t in = encode(ih, ipl, inner, sizeof(inner));
    Header oh = hdr(41, static_cast<uint16_t>(align4(in)));
    std::vector<uint8_t> opl(oh.len, 0);
    std::memcpy(opl.data(), inner, in);
    std::vector<uint8_t> outer(kTransferSize);
    CHECK(encodeTransfer(oh, opl.data(), outer.data()));
    outer[frameSize(oh.len) - 1] ^= 0xFF;  // break the outer CRC
    StreamParser sp;
    Collected c;
    CHECK(sp.feed(outer.data(), outer.size(), collect, &c) == 1);
    CHECK(c.headers.size() == 1 && c.headers[0].seq == 42);
    CHECK(sp.stats().badCrc == 1);
  }
  // Pure noise never yields a frame and never overflows.
  {
    StreamParser sp;
    uint32_t x = 12345;
    int frames = 0;
    for (int i = 0; i < 20000; ++i) {
      x = x * 1103515245u + 12345u;
      frames += sp.feed(static_cast<uint8_t>(x >> 16)) ? 1 : 0;
    }
    CHECK(frames == 0);
  }
}

struct FaultCtx {
  uint32_t corruptTransfer = 0xFFFFFFFF;
  LoopbackLink::Dir corruptDir = LoopbackLink::Dir::MasterToSlave;
  uint32_t dropTransfer = 0xFFFFFFFF;
};
bool fault(LoopbackLink::Dir dir, uint8_t* buf, size_t, uint32_t k, void* ctx) {
  auto* f = static_cast<FaultCtx*>(ctx);
  if (k == f->dropTransfer && dir == LoopbackLink::Dir::MasterToSlave) return false;
  if (k == f->corruptTransfer && dir == f->corruptDir) buf[20] ^= 0x01;
  return true;
}

void testLoopback() {
  LoopbackLink link;
  MasterTransport& m = link.master();
  SlaveTransport& s = link.slave();
  uint8_t tx[kTransferSize], rx[kTransferSize], got[kTransferSize];
  Header d;
  const uint8_t* p;

  // No transfer until the slave arms (READY low at boot).
  auto m0 = makeTransfer(hdr(100, 8));
  CHECK(!link.ready());
  CHECK(!m.transfer(m0.data(), rx, 10));
  CHECK(link.stats().notReady == 1);

  // Slave arms reply A; the transfer carries A back and m0 forward.
  auto a = makeTransfer(hdr(200, 8));
  s.arm(a.data());
  CHECK(link.ready());
  CHECK(m.transfer(m0.data(), rx, 10));
  CHECK(!link.ready());  // READY dropped at CS; needs a fresh arm
  CHECK(decode(rx, sizeof(rx), d, p) == DecodeError::None && d.seq == 200);
  CHECK(s.poll(got) && decode(got, sizeof(got), d, p) == DecodeError::None && d.seq == 100);
  CHECK(!s.poll(got));  // nothing new

  // A second transfer without arming fails; the reply is never stale.
  CHECK(!m.transfer(m0.data(), rx, 10));

  // Overrun: two transfers before the slave polls.
  s.arm(a.data());
  CHECK(m.transfer(m0.data(), rx, 10));
  s.arm(a.data());
  auto m1 = makeTransfer(hdr(101, 8));
  CHECK(m.transfer(m1.data(), rx, 10));
  CHECK(link.stats().overruns == 1);
  CHECK(s.poll(got) && decode(got, sizeof(got), d, p) == DecodeError::None && d.seq == 101);

  // Faults: corrupt master->slave is caught by the CRC; a dropped transfer
  // never reaches the slave.
  FaultCtx fc;
  link.setFault(fault, &fc);
  fc.corruptTransfer = link.stats().transfers;
  s.arm(a.data());
  CHECK(m.transfer(m0.data(), rx, 10));
  CHECK(s.poll(got) && decode(got, sizeof(got), d, p) == DecodeError::BadCrc);
  CHECK(decode(rx, sizeof(rx), d, p) == DecodeError::None);  // other direction fine

  fc.corruptTransfer = link.stats().transfers;
  fc.corruptDir = LoopbackLink::Dir::SlaveToMaster;
  s.arm(a.data());
  CHECK(m.transfer(m0.data(), rx, 10));
  CHECK(decode(rx, sizeof(rx), d, p) == DecodeError::BadCrc);
  CHECK(s.poll(got) && decode(got, sizeof(got), d, p) == DecodeError::None);

  // A dropped transfer still completes an RX for the slave: zeros, which
  // fail decode. poll() never loses a transfer (contract rule 2).
  fc.corruptTransfer = 0xFFFFFFFF;
  fc.dropTransfer = link.stats().transfers;
  s.arm(a.data());
  CHECK(m.transfer(m0.data(), rx, 10));
  CHECK(s.poll(got) && decode(got, sizeof(got), d, p) == DecodeError::BadMagic);

  // The reply lags by one: build each reply from what the slave last saw.
  link.setFault(nullptr, nullptr);
  uint16_t lastSeen = 0;
  Header r;
  r.seq = 0;
  CHECK(encodeTransfer(r, nullptr, tx));
  s.arm(tx);
  for (uint16_t k = 1; k <= 5; ++k) {
    auto mk = makeTransfer(hdr(k, 4));
    CHECK(m.transfer(mk.data(), rx, 10));
    CHECK(decode(rx, sizeof(rx), d, p) == DecodeError::None);
    CHECK(d.rack == static_cast<uint16_t>(k - 1));  // slave echoes last seq seen
    CHECK(s.poll(got) && decode(got, sizeof(got), d, p) == DecodeError::None);
    lastSeen = d.seq;
    r.seq = k;
    r.rack = lastSeen;
    CHECK(encodeTransfer(r, nullptr, tx));
    s.arm(tx);
  }
}
// A slave that behaves like the dispatcher: it arms only after poll(), and
// counts frames it accepted vs rejected. The master just keeps transferring.
// Faults hit transfers 3 (dropped), 5 (corrupt master->slave) and 7 (corrupt
// slave->master); the link must keep going with no manual arm().
struct FaultPlan {
  bool fault(LoopbackLink::Dir dir, uint8_t* buf, uint32_t k) {
    if (k == 3 && dir == LoopbackLink::Dir::MasterToSlave) return false;
    if (k == 5 && dir == LoopbackLink::Dir::MasterToSlave) buf[6] ^= 0x40;  // header byte
    if (k == 7 && dir == LoopbackLink::Dir::SlaveToMaster) buf[2] ^= 0x01;
    return true;
  }
};
bool planFault(LoopbackLink::Dir dir, uint8_t* buf, size_t, uint32_t k, void* ctx) {
  return static_cast<FaultPlan*>(ctx)->fault(dir, buf, k);
}

void testLoopbackRecovers() {
  LoopbackLink link;
  FaultPlan plan;
  link.setFault(planFault, &plan);
  MasterTransport& m = link.master();
  SlaveTransport& s = link.slave();

  uint8_t tx[kTransferSize], rx[kTransferSize], got[kTransferSize];
  Header h, d;
  const uint8_t* p;
  uint16_t slaveSeq = 0;
  int accepted = 0, rejected = 0, masterBad = 0, failedTransfers = 0;

  // setup(): first arm.
  h.seq = slaveSeq++;
  CHECK(encodeTransfer(h, nullptr, tx));
  s.arm(tx);

  for (uint16_t k = 0; k < 12; ++k) {
    Header mh;
    mh.seq = k;
    uint8_t mt[kTransferSize];
    CHECK(encodeTransfer(mh, nullptr, mt));
    if (!m.transfer(mt, rx, 10)) {
      ++failedTransfers;
      continue;
    }
    if (decode(rx, sizeof(rx), d, p) != DecodeError::None) ++masterBad;
    // loop(): poll, dispatch, then arm. Nothing else ever arms.
    if (s.poll(got)) {
      if (decode(got, sizeof(got), d, p) == DecodeError::None) ++accepted;
      else ++rejected;
      Header r;
      r.seq = slaveSeq++;
      CHECK(encodeTransfer(r, nullptr, tx));
      s.arm(tx);
    }
  }
  CHECK(failedTransfers == 0);  // never stalls
  CHECK(link.stats().notReady == 0);
  CHECK(accepted == 10 && rejected == 2);  // 3 dropped, 5 corrupt
  CHECK(masterBad == 1);                   // 7 corrupt on the way back
}
}  // namespace

int main() {
  testCrc();
  testFrameRoundTrip();
  testEncodeRejects();
  testDecodeErrors();
  testSeqHelpers();
  testMessages();
  testPacking();
  testStreamParser();
  testLoopback();
  testLoopbackRecovers();
  if (failures) {
    std::fprintf(stderr, "bridge_test: %d of %d checks failed\n", failures, checks);
    return 1;
  }
  std::fprintf(stderr, "bridge_test: all %d checks passed\n", checks);
  return 0;
}
