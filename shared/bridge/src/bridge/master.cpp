#include "bridge/master.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "bridge/packer.h"

namespace bridge {

static_assert(kMaxAudioFrames == 249, "audio_ buffer sized for 249 frames");

Master::Master(MasterTransport& t, const Config& c) : t_(t), cfg_(c) {}

void Master::log(const char* fmt, ...) {
  if (!cfg_.log) return;
  char line[160];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  cfg_.log(line, cfg_.logCtx);
}

void Master::pushAudio(const int16_t* in, size_t frames) {
  if (!cfg_.hold || cfg_.holdFrames == 0) return;
  const size_t cap = cfg_.holdFrames;
  for (size_t k = 0; k < frames; ++k) {
    if (holdSize_ == cap) {  // A2DP can't be paused: lose the oldest
      holdHead_ = (holdHead_ + 1) % cap;
      --holdSize_;
      ++stats_.holdDrops;
    }
    const size_t i = (holdHead_ + holdSize_) % cap;
    cfg_.hold[2 * i] = in[2 * k];
    cfg_.hold[2 * i + 1] = in[2 * k + 1];
    ++holdSize_;
  }
}

size_t Master::holdPeek(int16_t* out, size_t n) const {
  n = n < holdSize_ ? n : holdSize_;
  for (size_t k = 0; k < n; ++k) {
    const size_t i = (holdHead_ + k) % cfg_.holdFrames;
    out[2 * k] = cfg_.hold[2 * i];
    out[2 * k + 1] = cfg_.hold[2 * i + 1];
  }
  return n;
}

void Master::holdPop(size_t n) {
  holdHead_ = (holdHead_ + n) % cfg_.holdFrames;
  holdSize_ -= n;
}

Master::Slot* Master::slotFor(const Setting& s) {
  switch (s.type) {
    case msg::kSynthParam: return s.p.id >= 1 && s.p.id < kSynthSlots ? &synth_[s.p.id] : nullptr;
    case msg::kFxParam: return s.p.id >= 1 && s.p.id < kFxSlots ? &fx_[s.p.id] : nullptr;
    case msg::kEngineSource: return &engine_[kSlotSource];
    case msg::kEngineGain: return &engine_[kSlotGain];
    case msg::kEngineTone: return &engine_[kSlotTone];
    default: return nullptr;
  }
}

bool Master::set(const Setting& s) {
  if (!slotFor(s)) return false;
  const uint32_t h = setHead_.load(std::memory_order_relaxed);
  if (h - setTail_.load(std::memory_order_acquire) >= kSetQueue) return false;
  setQ_[h % kSetQueue] = s;
  setHead_.store(h + 1, std::memory_order_release);
  return true;
}

bool Master::sendMidi(const Midi& e) {
  if (e.type < 0x80 || e.type > 0xE0 || (e.type & 0x0F) || e.channel > 15 || e.data1 > 127 || e.data2 > 127)
    return false;
  const uint32_t h = midiHead_.load(std::memory_order_relaxed);
  if (h - midiTail_.load(std::memory_order_acquire) >= kMidiQueue) return false;
  midiQ_[h % kMidiQueue] = e;
  midiHead_.store(h + 1, std::memory_order_release);
  return true;
}

void Master::dropQueuedMidi() {
  const uint32_t h = midiHead_.load(std::memory_order_acquire);
  const uint32_t t = midiTail_.load(std::memory_order_relaxed);
  const uint32_t n = static_cast<uint32_t>(h - t + midiRetryN_);
  if (n) midiDropped_.fetch_add(n, std::memory_order_relaxed);
  midiTail_.store(h, std::memory_order_release);
  midiRetryN_ = 0;
}

void Master::drainSettings() {
  uint32_t t = setTail_.load(std::memory_order_relaxed);
  const uint32_t h = setHead_.load(std::memory_order_acquire);
  for (; t != h; ++t) {
    const Setting& s = setQ_[t % kSetQueue];
    if (Slot* slot = slotFor(s)) {
      slot->p = s.p;
      slot->set = true;
      slot->pending = true;  // latest value wins
    }
  }
  setTail_.store(t, std::memory_order_release);
}

void Master::markAllPending() {
  for (Slot& s : synth_) s.pending = s.set;
  for (Slot& s : fx_) s.pending = s.set;
  for (Slot& s : engine_) s.pending = s.set;
}

size_t Master::settingsPending() const {
  size_t n = 0;
  for (const Slot& s : synth_) n += s.pending;
  for (const Slot& s : fx_) n += s.pending;
  for (const Slot& s : engine_) n += s.pending;
  return n;
}

bool Master::startFirmware(uint32_t size, uint32_t crc, FwRead read, void* ctx) {
  const FwPhase p = fwPhase();
  if (p == FwPhase::Sending || p == FwPhase::Installing) return false;  // keep the running one
  fwAcked_.store(0, std::memory_order_relaxed);
  fwSize_ = size;
  if (!peerHello_ || versionMismatch_) return fwFail("no Teensy linked"), false;
  if (!(peer_.caps & msg::kCapFwUpdate))
    return fwFail("the Teensy firmware has no updater: flash it once over USB"), false;
  if (size == 0 || !read) return fwFail("empty image"), false;
  fwCrc_ = crc;
  fwRead_ = read;
  fwCtx_ = ctx;
  fwNext_ = fwInBatchEnd_ = 0;
  fwBeginSent_ = fwCommitSent_ = fwCommitInBatch_ = false;
  fwFailure_ = "";
  fwPhase_.store(FwPhase::Sending, std::memory_order_release);
  log("firmware update: %u bytes, crc %08x", unsigned(size), unsigned(crc));
  return true;
}

void Master::fwFail(const char* why) {
  fwFailure_ = why;
  fwPhase_.store(FwPhase::Failed, std::memory_order_release);
  log("firmware update failed: %s", why);
}

// One fw.* message per batch: begin, the data in order, then commit.
size_t Master::buildFwBatch(uint8_t* out) {
  MessageWriter w(out, kMaxPayload);
  fwCommitInBatch_ = false;
  if (!fwBeginSent_) {
    uint8_t* b = w.reserve(msg::kFwBegin, msg::kFwBeginSize);
    putU32(b, fwSize_);
    putU32(b + 4, fwCrc_);
    fwBeginSent_ = true;
  } else if (fwNext_ < fwSize_) {
    const uint32_t left = fwSize_ - fwNext_;
    const uint32_t n = left < msg::kFwChunk ? left : msg::kFwChunk;
    uint8_t* b = w.reserve(msg::kFwData, static_cast<uint16_t>(msg::kFwDataHeader + n));
    putU32(b, fwNext_);
    if (!fwRead_(fwNext_, b + msg::kFwDataHeader, n, fwCtx_)) {
      fwFail("could not read the stored image");
      return 0;
    }
    fwNext_ += n;
  } else if (!fwCommitSent_) {
    w.reserve(msg::kFwCommit, 0);
    fwCommitSent_ = fwCommitInBatch_ = true;
  }
  fwInBatchEnd_ = fwNext_;
  return w.size();
}

size_t Master::buildBatch(uint8_t* out) {
  settingsInBatch_ = 0;
  midiInBatchN_ = 0;
  if (fwPhase() == FwPhase::Sending) return buildFwBatch(out);
  // flow-control.md: keep batches to ~256 bytes while streaming, so audio
  // still gets most of each frame.
  constexpr size_t kBatchCap = 256;
  MessageWriter w(out, kBatchCap);
  if (streamStartPending_) {
    const uint8_t op = msg::kStreamStart;
    if (!w.add(msg::kStreamControl, &op, 1)) return 0;
    streamStartPending_ = false;
  }
  auto addParam = [&](uint8_t type, Slot& s) {
    if (!s.pending) return;
    uint8_t* b = w.reserve(type, msg::kParamSize);
    if (!b) return;  // full: next batch
    msg::encode(s.p, b);
    s.pending = false;
    ++settingsInBatch_;
  };
  auto addEngine = [&](EngineSlot k) {
    Slot& s = engine_[k];
    if (!s.pending) return;
    uint8_t* b = nullptr;
    if (k == kSlotSource) {
      b = w.reserve(msg::kEngineSource, 1);
      if (b) b[0] = static_cast<uint8_t>(s.p.v[0]);
    } else if (k == kSlotGain) {
      b = w.reserve(msg::kEngineGain, 4);
      if (b) msg::putF32(b, s.p.v[0]);
    } else {
      b = w.reserve(msg::kEngineTone, 8);
      if (b) {
        msg::putF32(b, s.p.v[0]);
        msg::putF32(b + 4, s.p.v[1]);
      }
    }
    if (!b) return;
    s.pending = false;
    ++settingsInBatch_;
  };
  addEngine(kSlotSource);
  addEngine(kSlotGain);
  addEngine(kSlotTone);
  for (int i = 1; i < kSynthSlots; ++i) addParam(msg::kSynthParam, synth_[i]);
  for (int i = 1; i < kFxSlots; ++i) addParam(msg::kFxParam, fx_[i]);

  // MIDI after the settings, so a setting sent before a note applies first
  // (SynthSource applies its settings before its notes anyway). Re-sent
  // note-offs go ahead of new events.
  midiInBatchN_ = 0;
  if (midiWaiting()) {
    const size_t room = w.maxBody() < msg::kMidiHeader ? 0 : (w.maxBody() - msg::kMidiHeader) / msg::kMidiEventSize;
    const size_t cap = room < kMidiPerBatch ? room : kMidiPerBatch;
    size_t n = 0;
    for (size_t i = 0; i < midiRetryN_ && n < cap; ++i) midiInBatch_[n++] = midiRetry_[i];
    const size_t retried = n;
    for (size_t i = retried; i < midiRetryN_; ++i) midiRetry_[i - retried] = midiRetry_[i];
    midiRetryN_ -= retried;
    uint32_t t = midiTail_.load(std::memory_order_relaxed);
    const uint32_t h = midiHead_.load(std::memory_order_acquire);
    for (; t != h && n < cap; ++t) midiInBatch_[n++] = midiQ_[t % kMidiQueue];
    midiTail_.store(t, std::memory_order_release);
    if (n) {
      uint8_t* b = w.reserve(msg::kMidiEvent, static_cast<uint16_t>(msg::kMidiHeader + n * msg::kMidiEventSize));
      b[0] = static_cast<uint8_t>(n);  // room was checked above
      b[1] = b[2] = b[3] = 0;
      for (size_t i = 0; i < n; ++i) {
        uint8_t* e = b + msg::kMidiHeader + i * msg::kMidiEventSize;
        e[0] = midiInBatch_[i].type;
        e[1] = midiInBatch_[i].channel;
        e[2] = midiInBatch_[i].data1;
        e[3] = midiInBatch_[i].data2;
      }
      midiInBatchN_ = n;
    }
  }
  return w.size();
}

void Master::linkLost() {
  peerHello_ = false;
  creditEst_ = 0;
  lastReplySeq_ = -1;
}

void Master::resetLinkTest() {
  testSent_ = 0;
  testRx_ = msg::LinkTestCounters();
  haveTestReport_ = false;
}

Master::Result Master::pollLinkTest(double now) {
  FramePacker pk(payload_);
  if (cfg_.hook) cfg_.hook(pk.writer(), now, cfg_.hookCtx);
  const size_t n = pk.writer().maxBody();
  uint8_t* b = n >= msg::kLinkTestHeader ? pk.writer().reserve(msg::kLinkTest, static_cast<uint16_t>(n)) : nullptr;
  if (b) msg::encodeLinkTest(testCounter_, b, n);
  Header h;
  h.seq = seq_++;
  h.len = static_cast<uint16_t>(pk.size());
  encodeTransfer(h, payload_, tx_);

  if (!t_.transfer(tx_, rx_, cfg_.timeoutMs)) {
    ++stats_.timeouts;
    return Result::Failed;
  }
  ++testCounter_;
  ++testSent_;
  ++stats_.transfers;
  lastXfer_ = now;

  Header rh;
  const uint8_t* rp;
  if (decode(rx_, sizeof(rx_), rh, rp) != DecodeError::None) {
    ++testRx_.crcErrors;
    ++stats_.badReplies;
    return Result::Transferred;
  }
  lastGood_ = now;
  MessageReader rd(rp, rh.len);
  Message m;
  while (rd.next(m)) {
    if (m.type == msg::kLinkTest) {
      uint32_t counter = 0;
      const bool ok = msg::checkLinkTest(m, counter);
      testRx_.received(ok, counter);
    } else if (m.type == msg::kLinkTestReport && msg::decode(m, testReport_)) {
      haveTestReport_ = true;
    }
  }
  if (rd.malformed()) ++testRx_.patternErrors;
  return Result::Transferred;
}

Master::Result Master::poll(double now) {
  if (cfg_.linkTest) return pollLinkTest(now);
  constexpr size_t kBlock = 128;

  // 1. Is a transfer due?
  const bool canSendAudio = peerHello_ && holdSize_ > 0 &&
                            creditEst_ >= static_cast<int64_t>(holdSize_ < kBlock ? holdSize_ : kBlock);
  const bool backToBack = canSendAudio && holdSize_ > kBlock;
  const double since = lastXfer_ < 0 ? 1e9 : now - lastXfer_;
  const bool dueBlock = canSendAudio && since >= kBlockSec;
  const bool idle = since >= kIdleSec;
  // Settings or MIDI to deliver, or a batch waiting for its ack: now, and
  // back to back until it's acked (flow-control.md, Polling).
  drainSettings();
  if (fwPhase() == FwPhase::Installing && now - fwInstallStart_ > kFwInstallTimeoutSec)
    fwFail("the Teensy did not come back after installing");
  const bool fwWork = fwPhase() == FwPhase::Sending;
  const bool dueWork =
      peerHello_ && !versionMismatch_ && (batchBytes_ || fwWork || midiWaiting() || settingsPending() > 0);
  if (!peerHello_ || versionMismatch_) dropQueuedMidi();  // nobody to play it: drop, don't burst later
  if (!(backToBack || dueBlock || dueWork || idle)) return Result::Idle;

  // No good frame for 500 ms: the peer is gone or reset. Hand-shake again.
  if (peerHello_ && now - lastGood_ > kSilenceSec) {
    log("no good frame for 500 ms, re-handshaking");
    peerHello_ = false;
    creditEst_ = 0;
    lastReplySeq_ = -1;
    ++stats_.rehandshakes;
  }

  // 2. A new batch once the last one is acked: stream start, settings, MIDI.
  if (peerHello_ && !versionMismatch_ && batchBytes_ == 0) {
    batchBytes_ = buildBatch(batch_);
    if (batchBytes_) batchSeq_ = nextRseq(batchSeq_);
  }

  // 3. Pack: the batch first, extras, then link.error 1 and/or hello, then
  // audio. During a mismatch hello keeps going too (errors.md: only hello
  // and error 1 pass), so a re-flashed peer can complete a handshake.
  FramePacker pk(payload_);
  if (batchBytes_) pk.addBatch(batch_, batchBytes_);
  if (cfg_.hook) cfg_.hook(pk.writer(), now, cfg_.hookCtx);
  if (versionMismatch_) {
    uint8_t* b = pk.writer().reserve(msg::kError, msg::kErrorSize);
    if (b) msg::encodeError(msg::kErrVersion, kVersion, 0, b);
  }
  if (!peerHello_) {
    lastHelloXfer_ = stats_.transfers;
    msg::Hello h;
    std::strncpy(h.build, cfg_.build ? cfg_.build : "", sizeof(h.build) - 1);
    uint8_t* b = pk.writer().reserve(msg::kHello, msg::kHelloSize);
    if (b) msg::encode(h, b);
  }
  size_t sentNow = 0;
  if (peerHello_ && !versionMismatch_ && creditEst_ > 0) {
    size_t want = holdSize_;
    if (want > static_cast<size_t>(creditEst_)) want = static_cast<size_t>(creditEst_);
    const size_t n = holdPeek(audio_, want < kMaxAudioFrames ? want : kMaxAudioFrames);
    sentNow = pk.addAudio(audio_, n);
  }
  Header h;
  h.seq = seq_++;
  h.rseq = batchSeq_;
  if (batchBytes_) h.flags |= kFlagReliable;
  h.len = static_cast<uint16_t>(pk.size());
  encodeTransfer(h, payload_, tx_);

  // 4. Transfer.
  if (!t_.transfer(tx_, rx_, cfg_.timeoutMs)) {
    ++stats_.timeouts;
    return Result::Failed;
  }
  lastXfer_ = now;
  ++stats_.transfers;
  if (sentNow) {
    holdPop(sentNow);
    stats_.sentFrames += sentNow;
  }
  handleReply(now, sentNow);
  return Result::Transferred;
}

void Master::handleReply(double now, size_t sentNow) {
  // The reply's credit predates this transfer's audio: subtract what we sent.
  Header rh;
  const uint8_t* rp;
  if (decode(rx_, sizeof(rx_), rh, rp) != DecodeError::None) {
    ++stats_.badReplies;
    creditEst_ -= static_cast<int64_t>(sentNow);
    return;
  }
  if (rh.version != kVersion) {
    if (!versionMismatch_)
      log("version mismatch: peer major %u, ours %u; link stopped", unsigned(rh.version), unsigned(kVersion));
    versionMismatch_ = true;
    peerHello_ = false;
    lastReplySeq_ = -1;
    return;
  }
  lastGood_ = now;

  // A backstop re-send repeats the last reply (same seq). Its CRC is good,
  // so it counts as a sign of life, but everything else in it is old: the
  // credit, and any hello, stats or log (an old hello would look like a
  // peer reset). Skip it.
  if (static_cast<int32_t>(rh.seq) == lastReplySeq_) {
    ++stats_.staleReplies;
    creditEst_ -= static_cast<int64_t>(sentNow);
    return;
  }
  lastReplySeq_ = rh.seq;
  creditEst_ = static_cast<int64_t>(rh.credit) - static_cast<int64_t>(sentNow);

  // A good reply in our major version ends a mismatch, unless the peer
  // still reports one (link.error 1, below). Its hello then completes the
  // handshake as usual.
  const bool wasMismatch = versionMismatch_;
  versionMismatch_ = false;

  if (batchBytes_ && rh.rack == batchSeq_) {  // acked: the next batch may go
    batchBytes_ = 0;
    if (fwPhase() == FwPhase::Sending) {
      fwAcked_.store(fwInBatchEnd_, std::memory_order_relaxed);
      if (fwCommitInBatch_) {
        fwCommitInBatch_ = false;
        fwInstallStart_ = now;
        fwPhase_.store(FwPhase::Installing, std::memory_order_release);
        log("firmware update: commit acked, the Teensy is installing");
      }
    }
    ++stats_.batchesAcked;
    settingsAcked_ += settingsInBatch_;
    settingsInBatch_ = 0;
    midiAcked_.fetch_add(static_cast<uint32_t>(midiInBatchN_), std::memory_order_relaxed);
  }

  MessageReader rd(rp, rh.len);
  Message m;
  while (rd.next(m)) {
    if (m.type == msg::kHello && msg::decode(m, peer_)) {
      // Replies lag by one, so hellos keep coming for a transfer or two
      // after ours stop. One later than that means the peer restarted.
      if (peerHello_ && stats_.transfers - lastHelloXfer_ > 2) {
        log("peer reset (link.hello after handshake), re-handshaking");
        ++stats_.peerResets;
        peerHello_ = false;
        creditEst_ = 0;
        lastReplySeq_ = -1;
        continue;
      }
      if (!peerHello_) {
        log("handshake ok, peer \"%s\" v%u.%u", peer_.build, unsigned(rh.version), unsigned(peer_.versionMinor));
        if (fwPhase() == FwPhase::Sending) fwFail("the link reset during the upload");
        if (fwPhase() == FwPhase::Installing) {
          fwPhase_.store(FwPhase::Done, std::memory_order_release);
          log("firmware update: done, the Teensy is back");
        }
        dropQueuedMidi();  // the peer restarted: notes for its old state are stale
        midiInBatchN_ = 0;
        batchBytes_ = 0;  // a completed handshake restarts the batch count
        batchSeq_ = 0;
        streamStartPending_ = true;  // so the peer plays the stream
        markAllPending();            // and has every setting again (errors.md: peer reset)
      }
      peerHello_ = true;
    } else if (m.type == msg::kError && m.n >= msg::kErrorSize && m.body[0] == msg::kErrVersion) {
      if (!wasMismatch)
        log("peer reports version mismatch (its major %u); link stopped", unsigned(m.body[1]));
      versionMismatch_ = true;
      peerHello_ = false;
    } else if (m.type == msg::kError && m.n >= msg::kErrorSize && m.body[0] == msg::kErrBusy) {
      // A queue on the Teensy was full: send that type's latest values again.
      const uint8_t type = m.body[1];
      log("peer busy for message 0x%02x, re-sending", unsigned(type));
      for (Slot& s : synth_) if (type == msg::kSynthParam && s.set) s.pending = true;
      for (Slot& s : fx_) if (type == msg::kFxParam && s.set) s.pending = true;
      if (type == msg::kEngineSource && engine_[kSlotSource].set) engine_[kSlotSource].pending = true;
      if (type == msg::kEngineGain && engine_[kSlotGain].set) engine_[kSlotGain].pending = true;
      if (type == msg::kEngineTone && engine_[kSlotTone].set) engine_[kSlotTone].pending = true;
      if (type == msg::kMidiEvent) {
        // The whole midi.event was dropped. Re-send its note-offs only: a
        // late note-on is worse than a missed one (messages.md).
        for (size_t i = 0; i < midiInBatchN_; ++i) {
          const Midi& e = midiInBatch_[i];
          const bool off = e.type == 0x80 || (e.type == 0x90 && e.data2 == 0);
          if (off && midiRetryN_ < kMidiPerBatch) midiRetry_[midiRetryN_++] = e;
          else midiDropped_.fetch_add(1, std::memory_order_relaxed);
        }
        midiInBatchN_ = 0;
      }
    } else if (m.type == msg::kError && m.n >= msg::kErrorSize && m.body[0] == msg::kErrBadMessage &&
               m.body[1] >= msg::kFwBegin && m.body[1] <= msg::kFwCommit) {
      if (fwPhase() == FwPhase::Sending) fwFail("the Teensy firmware has no updater: flash it once over USB");
    } else if (m.type == msg::kFwStatus) {
      msg::FwStatus st;
      // Also while Installing: a failed check comes in the reply that acks fw.commit.
      const FwPhase p = fwPhase();
      if (msg::decode(m, st) && st.state == msg::kFwFailed && (p == FwPhase::Sending || p == FwPhase::Installing))
        fwFail(msg::fwErrorText(st.error));
    } else if (m.type == msg::kEngineStats && msg::decode(m, peerStats_)) {
      haveStats_ = true;
    } else if (m.type == msg::kLog) {
      log("peer: %.*s", int(m.n), reinterpret_cast<const char*>(m.body));
    }
  }
  if (wasMismatch && !versionMismatch_) log("peer speaks our version again");
}

}  // namespace bridge
