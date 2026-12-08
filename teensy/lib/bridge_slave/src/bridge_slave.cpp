#include "bridge_slave.h"

#include <cmath>
#include <cstring>

#include "bridge/crc32.h"
#include "bridge/packer.h"
#include "bridge/protocol.h"

using namespace bridge;

namespace {

uint8_t sourceToWire(Engine::Source s) {
  switch (s) {
    case Engine::Source::Tone: return msg::kSrcTone;
    case Engine::Source::Synth: return msg::kSrcSynth;
    case Engine::Source::Stream: return msg::kSrcStream;
    default: return msg::kSrcSilence;
  }
}

bool wireToSource(uint8_t w, Engine::Source& s) {
  switch (w) {
    case msg::kSrcSilence: s = Engine::Source::Silence; return true;
    case msg::kSrcTone: s = Engine::Source::Tone; return true;
    case msg::kSrcSynth: s = Engine::Source::Synth; return true;
    case msg::kSrcStream: s = Engine::Source::Stream; return true;
    default: return false;
  }
}

int toInt(float v) { return static_cast<int>(std::lround(v)); }

// Wire values are stable; the C++ enum may change.
Arpeggiator::Mode arpMode(uint8_t wire) {
  switch (wire) {
    case msg::kArpDown: return Arpeggiator::Mode::Down;
    case msg::kArpUpDown: return Arpeggiator::Mode::UpDown;
    case msg::kArpRandom: return Arpeggiator::Mode::Random;
    case msg::kArpPlayed: return Arpeggiator::Mode::Played;
    default: return Arpeggiator::Mode::Up;
  }
}

// RAII for BridgePlatform::lockAudio().
class AudioLock {
 public:
  explicit AudioLock(BridgePlatform& p) : p_(p) { p_.lockAudio(); }
  ~AudioLock() { p_.unlockAudio(); }

 private:
  BridgePlatform& p_;
};

}  // namespace

BridgeSlave::BridgeSlave(SlaveTransport& link, Engine& engine, SynthSource& synth, BridgePlatform& platform,
                         const char* build)
    : link_(link), engine_(engine), synth_(synth), platform_(platform) {
  std::strncpy(build_, build, sizeof(build_) - 1);
}

void BridgeSlave::begin() {
  nextStatsMs_ = platform_.millis();
  buildReply();
  link_.arm(tx_);
}

bool BridgeSlave::service() {
  // fw.commit was accepted and its reply has had time to go out: install.
  if (fwInstallDue_ && static_cast<int32_t>(platform_.millis() - fwInstallAt_) >= 0) {
    fwInstallDue_ = false;
    fw_->install(fwStatus_.size);  // the board reboots; a test store returns
  }
  if (!link_.poll(rx_)) return false;
  stats_.transfers++;

  Header h;
  const uint8_t* payload = nullptr;
  const DecodeError e = decode(rx_, sizeof(rx_), h, payload);
  linkTest_.received(e, h, payload);  // counts, and enters test mode on link.test
  if (e != DecodeError::None) {
    // Garbage, a short transfer, or zeros for a missed one: count it, and
    // reply as usual so the link keeps moving.
    stats_.badFrames++;
    crcErrors_++;
  } else {
    dispatch(h, payload);
  }

  const uint32_t now = platform_.millis();
  if (static_cast<int32_t>(now - nextStatsMs_) >= 0) {
    statsDue_ = true;
    nextStatsMs_ = now + kStatsPeriodMs;
  }
  buildReply();
  link_.arm(tx_);
  return true;
}

void BridgeSlave::resetBatches() {
  rxAccepted_ = 0;
  txRseq_ = 0;
  batchLen_ = 0;
  pendingW_.clear();
}

void BridgeSlave::dispatch(const Header& h, const uint8_t* payload) {
  // Another major version: drop everything but say so (link.error 1, U).
  if (h.version != kVersion) {
    stats_.versionErrors++;
    versionErrorDue_ = true;
    return;
  }
  versionErrorDue_ = false;

  if (haveMasterSeq_ && h.seq != static_cast<uint16_t>(lastMasterSeq_ + 1))
    stats_.lostFrames += static_cast<uint16_t>(h.seq - lastMasterSeq_ - 1);
  lastMasterSeq_ = h.seq;
  haveMasterSeq_ = true;

  // The master's link.hello restarts both sides' batch counters. A frame
  // that carries it carries nothing else (docs/bridge/errors.md).
  {
    MessageReader rd(payload, h.len);
    Message m;
    while (rd.next(m)) {
      if (m.type == msg::kHello) {
        linkTest_.exit();  // a hello ends any link test
        stats_.handshakes++;
        resetBatches();
        linked_ = true;
        helloDue_ = true;  // answer it in the next reply
        return;
      }
    }
  }
  if (!linked_) return;  // nothing but hello counts before the handshake

  // Our batch is acked once the master's rack catches up with it.
  if (batchLen_ && h.rack == txRseq_) batchLen_ = 0;

  // Reliable batch: new (apply), duplicate (skip its R messages), or
  // anything else (the master reset or we did: ask for a new handshake).
  bool applyReliable = false;
  if (h.flags & kFlagReliable) {
    if (h.rseq == nextRseq(rxAccepted_)) {
      applyReliable = true;
      rxAccepted_ = h.rseq;
      batchRseq_ = h.rseq;
      stats_.batches++;
    } else if (h.rseq == rxAccepted_) {
      stats_.duplicates++;
    } else {
      stats_.resets++;
      linked_ = false;
      helloDue_ = true;
      return;
    }
  }

  MessageReader rd(payload, h.len);
  Message m;
  // A host sim's virtual clock first: the frame "arrives" at that time, so
  // audio is rendered up to it before this frame's audio goes in.
  while (rd.next(m)) {
    uint64_t t;
    if (m.type == msg::kSimClock && msg::decodeClock(m, t)) platform_.simClock(t);
  }
  rd = MessageReader(payload, h.len);
  while (rd.next(m)) {
    // link.error 1 (version mismatch) is the one unreliable link.error: it
    // travels outside batches, so it isn't skipped with the R messages.
    const bool versionError = m.type == msg::kError && m.n >= 1 && m.body[0] == msg::kErrVersion;
    if (msg::isReliable(m.type) && !applyReliable && !versionError) continue;
    apply(m);
  }
  if (rd.malformed()) stats_.badFrames++;
}

void BridgeSlave::error(uint8_t code, uint8_t type) {
  if (code == msg::kErrBadMessage) stats_.badMessages++;
  if (code == msg::kErrBusy) stats_.busy++;
  uint8_t body[msg::kErrorSize];
  msg::encodeError(code, type, batchRseq_, body);
  if (!pendingW_.add(msg::kError, body, msg::kErrorSize)) stats_.errorsDropped++;
}

void BridgeSlave::apply(const Message& m) {
  switch (m.type) {
    case msg::kAudioFrames: {
      if (m.n < 4) return;
      size_t count = getU16(m.body);
      if (count > kMaxAudioFrames || m.n < 4 + 4 * count) {
        stats_.badMessages++;  // U: nothing to report back
        return;
      }
      Frame frames[kMaxAudioFrames];
      for (size_t i = 0; i < count; ++i) {
        frames[i].l = static_cast<int16_t>(getU16(m.body + 4 + 4 * i));
        frames[i].r = static_cast<int16_t>(getU16(m.body + 6 + 4 * i));
      }
      const size_t pushed = engine_.fifo().push(frames, count);
      stats_.audioFrames += static_cast<uint32_t>(pushed);
      stats_.audioDropped += static_cast<uint32_t>(count - pushed);
      return;
    }
    case msg::kStatusRequest: statsDue_ = true; return;
    case msg::kError:
      if (m.n >= 1 && m.body[0] == msg::kErrVersion) stats_.versionErrors++;  // the master saw ours differ
      return;
    case msg::kStreamControl: applyStreamControl(m); return;
    case msg::kMidiEvent: applyMidi(m); return;
    case msg::kEngineSource:
    case msg::kEngineGain:
    case msg::kEngineTone: applyEngine(m); return;
    case msg::kSynthParam: applySynthParam(m); return;
    case msg::kFxParam: applyFxParam(m); return;
    case msg::kSynthVoice: applyVoice(m); return;
    case msg::kFwBegin:
    case msg::kFwData:
    case msg::kFwCommit: applyFirmware(m); return;
    default: return;  // link.error from the master, link.log, unknown types: skip
  }
}

void BridgeSlave::applyStreamControl(const Message& m) {
  if (m.n < 1 || m.body[0] > msg::kStreamFlush) return error(msg::kErrBadMessage, m.type);
  switch (m.body[0]) {
    case msg::kStreamStart: {
      AudioLock lock(platform_);
      if (!streaming_) {
        saved_ = engine_.source();
        streaming_ = true;
      }
      engine_.setSource(Engine::Source::Stream);
      return;
    }
    case msg::kStreamStop: {
      if (!streaming_) return;
      AudioLock lock(platform_);
      engine_.setSource(saved_);
      streaming_ = false;
      return;
    }
    case msg::kStreamFlush:
      engine_.flush();
      return;
  }
}

void BridgeSlave::applyMidi(const Message& m) {
  if (m.n < msg::kMidiHeader) return error(msg::kErrBadMessage, m.type);
  const size_t count = m.body[0];
  if (m.n < msg::kMidiHeader + msg::kMidiEventSize * count) return error(msg::kErrBadMessage, m.type);
  // Validate all, then check room for all: a midi.event is all or nothing.
  const uint8_t* e = m.body + msg::kMidiHeader;
  for (size_t i = 0; i < count; ++i, e += msg::kMidiEventSize) {
    const uint8_t t = e[0];
    if (t < 0x80 || t > 0xE0 || (t & 0x0F) || e[1] > 15) return error(msg::kErrBadMessage, m.type);
  }
  if (SynthSource::Queue::kCapacity - synth_.queue().size() < count) return error(msg::kErrBusy, m.type);
  e = m.body + msg::kMidiHeader;
  for (size_t i = 0; i < count; ++i, e += msg::kMidiEventSize) {
    midi::Event ev{static_cast<midi::Type>(e[0]), e[1], static_cast<uint8_t>(e[2] & 0x7F),
                   static_cast<uint8_t>(e[3] & 0x7F), midi::Source::Bridge};
    synth_.post(ev);  // room was checked; this is the only producer besides USB, same thread
  }
  stats_.midiEvents += static_cast<uint32_t>(count);
}

void BridgeSlave::applyEngine(const Message& m) {
  switch (m.type) {
    case msg::kEngineSource: {
      Engine::Source s;
      if (m.n < 1 || !wireToSource(m.body[0], s)) return error(msg::kErrBadMessage, m.type);
      AudioLock lock(platform_);
      engine_.setSource(s);
      streaming_ = false;  // an explicit choice wins over stream.control's restore
      return;
    }
    case msg::kEngineGain: {
      if (m.n < 4) return error(msg::kErrBadMessage, m.type);
      const float g = msg::getF32(m.body);
      if (!(g >= 0.0f && g <= 1.0f)) return error(msg::kErrBadMessage, m.type);
      AudioLock lock(platform_);
      engine_.setGain(g);
      return;
    }
    case msg::kEngineTone: {
      if (m.n < 8) return error(msg::kErrBadMessage, m.type);
      const float hz = msg::getF32(m.body), amp = msg::getF32(m.body + 4);
      if (!(hz > 0.0f && hz < 22050.0f && amp >= 0.0f && amp <= 1.0f)) return error(msg::kErrBadMessage, m.type);
      AudioLock lock(platform_);
      engine_.setToneFrequency(hz);
      engine_.setToneAmplitude(amp);
      return;
    }
  }
}

ParamResult applyParam(SynthSource& synth, uint8_t type, const msg::Param& p) {
  for (float v : p.v)
    if (!std::isfinite(v)) return ParamResult::Bad;
  const float* v = p.v;
  bool ok;
  if (type == msg::kSynthParam) {
    switch (p.id) {
      case msg::kSynthAdsr:       ok = synth.setAdsr(v[0], v[1], v[2], v[3]); break;
      case msg::kSynthClearAdsr:  ok = synth.clearAdsr(); break;
      case msg::kSynthFilter:     ok = synth.setFilter(v[0], v[1]); break;
      case msg::kSynthBrightness: ok = synth.setBrightness(v[0]); break;
      case msg::kSynthVibrato:    ok = synth.setVibrato(v[0], v[1]); break;
      case msg::kSynthTremolo:    ok = synth.setTremolo(v[0], v[1]); break;
      case msg::kSynthGlide:      ok = synth.setGlide(v[0]); break;
      case msg::kSynthMono:       ok = synth.setMono(v[0] != 0.0f); break;
      case msg::kSynthTune:       ok = synth.setTune(v[0]); break;
      case msg::kSynthAlgorithm:  ok = synth.setAlgorithm(toInt(v[0])); break;
      case msg::kSynthFeedback:   ok = synth.setFeedback(toInt(v[0])); break;
      case msg::kSynthArp: {
        const int mode = toInt(v[0]);
        if (mode > msg::kArpPlayed) return ParamResult::Bad;
        ok = mode < 0 ? synth.setArp(false)
                      : synth.setArp(true, arpMode(static_cast<uint8_t>(mode)), v[1], toInt(v[2]), v[3]);
        break;
      }
      case msg::kSynthArpLatch:   ok = synth.setArpLatch(v[0] != 0.0f); break;
      default: return ParamResult::Bad;
    }
  } else if (type == msg::kFxParam) {
    switch (p.id) {
      case msg::kFxChorus:    ok = synth.setChorus(v[0], v[1]); break;
      case msg::kFxDelay:     ok = synth.setDelay(v[0], v[1], v[2]); break;
      case msg::kFxDelaySync: ok = synth.setDelaySync(v[0], v[1], v[2], v[3]); break;
      case msg::kFxTempo:     ok = synth.setTempo(v[0]); break;
      case msg::kFxReverb:    ok = synth.setReverb(v[0], v[1]); break;
      default: return ParamResult::Bad;
    }
  } else {
    return ParamResult::Bad;
  }
  return ok ? ParamResult::Ok : ParamResult::Busy;
}

void BridgeSlave::applySynthParam(const Message& m) {
  msg::Param p;
  if (!msg::decode(m, p)) return error(msg::kErrBadMessage, m.type);
  switch (applyParam(synth_, m.type, p)) {
    case ParamResult::Ok: return;
    case ParamResult::Busy: return error(msg::kErrBusy, m.type);
    case ParamResult::Bad: return error(msg::kErrBadMessage, m.type);
  }
}

void BridgeSlave::applyFxParam(const Message& m) { applySynthParam(m); }  // applyParam tells them apart

void BridgeSlave::applyVoice(const Message& m) {
  if (m.n < msg::kVoiceHeader) return error(msg::kErrBadMessage, m.type);
  const uint8_t format = m.body[0];
  const uint8_t* data = m.body + msg::kVoiceHeader;
  const size_t size = m.n - msg::kVoiceHeader;
  bool ok;
  if (format == msg::kVoiceVced && size >= msg::kVcedSize)
    ok = synth_.postVoice(data, false);
  else if (format == msg::kVoicePacked && size >= msg::kPackedSize)
    ok = synth_.postVoice(data, true);
  else
    return error(msg::kErrBadMessage, m.type);
  if (!ok) error(msg::kErrBusy, m.type);
}

void BridgeSlave::fwFail(uint8_t error) {
  fwStatus_.state = msg::kFwFailed;
  fwStatus_.error = error;
}

// The batches deliver fw.* in order and exactly once, so the checks here
// are against bugs and a master that restarted, not a lossy link.
void BridgeSlave::applyFirmware(const Message& m) {
  if (!fw_) return error(msg::kErrBadMessage, m.type);
  switch (m.type) {
    case msg::kFwBegin: {
      if (m.n < msg::kFwBeginSize) return error(msg::kErrBadMessage, m.type);
      const uint32_t size = getU32(m.body);
      fwStatus_ = msg::FwStatus();
      fwStatus_.size = size;
      fwCrc_ = getU32(m.body + 4);
      fwErased_ = 0;
      fwInstallDue_ = false;
      if (size == 0 || size > fw_->capacity()) return fwFail(msg::kFwTooBig);
      fwStatus_.state = msg::kFwReceiving;
      // Silence while flashing: erases stop interrupts for tens of ms.
      AudioLock lock(platform_);
      engine_.setSource(Engine::Source::Silence);
      streaming_ = false;
      return;
    }
    case msg::kFwData: {
      if (fwStatus_.state != msg::kFwReceiving) {
        if (fwStatus_.state != msg::kFwFailed) fwFail(msg::kFwBadOffset);
        return;
      }
      if (m.n < msg::kFwDataHeader) return error(msg::kErrBadMessage, m.type);
      const uint32_t offset = getU32(m.body);
      const uint32_t n = m.n - msg::kFwDataHeader;
      if (offset != fwStatus_.written || n > fwStatus_.size - offset) return fwFail(msg::kFwBadOffset);
      while (fwErased_ < offset + n) {
        if (!fw_->eraseSector(fwErased_)) return fwFail(msg::kFwFlash);
        fwErased_ += FirmwareStore::kSector;
      }
      if (!fw_->write(offset, m.body + msg::kFwDataHeader, n)) return fwFail(msg::kFwFlash);
      fwStatus_.written += n;
      return;
    }
    case msg::kFwCommit: {
      if (fwStatus_.state != msg::kFwReceiving) {
        if (fwStatus_.state != msg::kFwFailed) fwFail(msg::kFwIncomplete);
        return;
      }
      if (fwStatus_.written != fwStatus_.size) return fwFail(msg::kFwIncomplete);
      if (crc32(fw_->data(), fwStatus_.size) != fwCrc_) return fwFail(msg::kFwBadCrc);
      if (!msg::isUpdatableImage(fw_->data(), fwStatus_.size)) return fwFail(msg::kFwNotImage);
      fwStatus_.state = msg::kFwInstalling;
      fwInstallDue_ = true;
      fwInstallAt_ = platform_.millis() + kInstallDelayMs;
      return;
    }
  }
}

void BridgeSlave::buildReply() {
  if (linkTest_.active()) {
    // Test mode: the report and our own full-width link.test, nothing else.
    uint8_t* payload = tx_ + kHeaderSize;
    MessageWriter w(payload);
    linkTest_.addReply(w);
    Header h;
    h.seq = seq_++;
    h.rack = rxAccepted_;
    h.len = static_cast<uint16_t>(w.size());
    encodeTransfer(h, payload, tx_);
    return;
  }

  // Start our next batch if the last one is acked and errors are waiting.
  if (batchLen_ == 0 && pendingW_.size() > 0) {
    std::memcpy(batch_, pending_, pendingW_.size());
    batchLen_ = pendingW_.size();
    pendingW_.clear();
    txRseq_ = nextRseq(txRseq_);
  }

  uint8_t* payload = tx_ + kHeaderSize;
  FramePacker pack(payload);
  pack.addBatch(batch_, batchLen_);  // first, by the packing rule
  MessageWriter& w = pack.writer();

  if (helloDue_) {
    msg::Hello hello;
    hello.caps = msg::kCapStream | msg::kCapSynth | (synth_.effectsOk() ? msg::kCapFx : 0u) |
                 (fw_ ? msg::kCapFwUpdate : 0u);
    std::memcpy(hello.build, build_, sizeof(hello.build));
    if (uint8_t* b = w.reserve(msg::kHello, msg::kHelloSize)) msg::encode(hello, b);
    // Before the handshake, keep saying hello in every reply. After it,
    // once per master hello.
    helloDue_ = !linked_;
  }
  if (versionErrorDue_) {
    uint8_t b[msg::kErrorSize];
    msg::encodeError(msg::kErrVersion, kVersion, 0, b);
    w.add(msg::kError, b, msg::kErrorSize);
  }

  size_t fill;
  if (statsDue_) {
    statsDue_ = false;
    msg::EngineStats es;
    msg::SynthStatus ss;
    {
      AudioLock lock(platform_);
      const Engine::Stats& st = engine_.stats();
      es.blocks = st.blocks;
      es.underruns = st.underruns;
      es.dropped = st.dropped;
      es.repeated = st.repeated;
      es.buffering = engine_.buffering() ? 1 : 0;
      es.source = sourceToWire(engine_.source());
      ss.notesPlaying = synth_.synth().notesPlaying();
    }
    fill = engine_.fifo().size();
    es.fifoFill = static_cast<uint16_t>(fill > 0xFFFF ? 0xFFFF : fill);
    const float cpu = platform_.cpuPercent() * 100.0f;
    es.cpuX100 = static_cast<uint16_t>(cpu < 0 ? 0 : cpu > 65535 ? 65535 : cpu);
    es.crcErrors = crcErrors_;
    ss.effectsOk = synth_.effectsOk() ? 1 : 0;
    ss.midiDropped = synth_.queue().dropped();
    ss.settingsDropped = synth_.settings().dropped();
    if (uint8_t* b = w.reserve(msg::kEngineStats, msg::kEngineStatsSize)) msg::encode(es, b);
    if (uint8_t* b = w.reserve(msg::kSynthStatus, msg::kSynthStatusSize)) msg::encode(ss, b);
  } else {
    fill = engine_.fifo().size();
  }

  if (fwStatus_.state != msg::kFwIdle) {  // every reply while an update is on
    if (uint8_t* b = w.reserve(msg::kFwStatus, msg::kFwStatusSize)) msg::encode(fwStatus_, b);
  }

  Header h;
  h.flags = batchLen_ ? kFlagReliable : 0;
  h.seq = seq_++;
  h.rseq = txRseq_;
  h.rack = rxAccepted_;
  const size_t free = fill < Engine::kFifoFrames ? Engine::kFifoFrames - fill : 0;
  h.credit = static_cast<uint16_t>(free > 0xFFFF ? 0xFFFF : free);
  h.len = static_cast<uint16_t>(pack.size());
  encodeTransfer(h, payload, tx_);
}
