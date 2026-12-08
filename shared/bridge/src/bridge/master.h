// The ESP32 side of the bridge protocol (docs/bridge/), as one class shared
// by the firmware (esp32/src/bridge_task.cpp) and the host sim
// (esp32/host/esp32_sim.cpp). Plain C++: no clock, no threads, no I/O
// besides the MasterTransport it is given.
//
//  - audio from the source (A2DP, or a stand-in) goes into a hold buffer,
//    oldest dropped when full (flow-control.md)
//  - poll(now) decides whether a transfer is due, packs the frame (batch
//    first, then audio within the peer's credit), runs it and reads the reply
//  - link.hello handshake; a major version mismatch stops audio and sends
//    link.error 1 (with hello, so a re-flashed peer recovers without a
//    reboot); 500 ms without a good frame or a link.hello after the
//    handshake means hand-shake again (errors.md)
//  - one reliable batch in flight: stream.control start after every
//    handshake, resent with the same rseq until acked (reliability.md)
//  - a stale (backstop) reply counts as a sign of life and nothing else
//
// Settings (synth.param, fx.param, engine.*) are queued with set() from one
// other task (e.g. the HTTP server) through a lock-free queue, coalesced by
// id (latest value wins), sent in reliable batches of at most 256 bytes, and
// all re-sent after every handshake (errors.md: peer reset).
//
// MIDI (midi.event) is queued with sendMidi() and goes into the same
// batches after the settings, in order, never coalesced. Notes queued while
// the link is down are dropped (late notes are worse than missing ones),
// and so are notes lost to a peer reset; on Busy only the note-offs are
// re-sent (messages.md).
//
// New settings or MIDI go out on the next poll(), and transfers run back to
// back until their batch is acked (flow-control.md, Polling), so a note
// reaches the Teensy within a transfer or two instead of the 10 ms idle step.
//
// startFirmware() sends a Teensy firmware image (fw.* messages) as
// reliable batches, one 512-byte chunk each, while settings and MIDI wait.
// After fw.commit is acked the Teensy installs and reboots; the next
// handshake ends the update. A handshake before that fails it.
//
// Config::linkTest switches to bench bring-up: every poll() runs a transfer
// carrying only a full-width link.test (no hello, no audio), and checks the
// slave's link.test and link.test_report coming back (protocol.h).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "bridge/frame.h"
#include "bridge/message.h"
#include "bridge/protocol.h"
#include "bridge/transport.h"

namespace bridge {

class Master {
 public:
  enum class Result : uint8_t {
    Idle,         // nothing due; call again later
    Transferred,  // one transfer ran and its reply was handled
    Failed,       // the transfer failed (READY timeout or link error)
  };

  struct Stats {
    uint32_t transfers = 0, timeouts = 0, badReplies = 0, staleReplies = 0;
    uint32_t peerResets = 0, rehandshakes = 0, batchesAcked = 0;
    uint64_t sentFrames = 0, holdDrops = 0;
  };

  using LogFn = void (*)(const char* line, void* ctx);
  // Adds extra messages after the batch, e.g. the host sim's sim.clock.
  using FrameHook = void (*)(MessageWriter& w, double now, void* ctx);

  struct Config {
    int16_t* hold = nullptr;  // caller storage: 2 * holdFrames samples, interleaved L/R
    size_t holdFrames = 0;
    uint32_t timeoutMs = 50;  // READY wait per transfer
    const char* build = "esp32";  // goes in link.hello (15 chars max)
    LogFn log = nullptr;
    void* logCtx = nullptr;
    FrameHook hook = nullptr;
    void* hookCtx = nullptr;
    bool linkTest = false;  // bench mode: link.test only, back to back
  };

  // One setting on its way to the Teensy. type is the message type
  // (msg::kSynthParam, kFxParam, kEngineSource, kEngineGain, kEngineTone);
  // for the engine messages, the values are in p.v (source: v[0] = wire value).
  struct Setting {
    uint8_t type = 0;
    msg::Param p;
  };

  // One MIDI channel-voice message (midi.event): type is the status nibble
  // (0x80..0xE0), channel 0..15.
  struct Midi {
    uint8_t type = 0x90, channel = 0, data1 = 0, data2 = 0;
  };

  static constexpr double kBlockSec = 128.0 / 44100.0;  // streaming cadence
  static constexpr double kIdleSec = 0.010;             // handshake, telemetry, credit
  static constexpr double kSilenceSec = 0.5;            // no good frame: hand-shake again

  Master(MasterTransport& t, const Config& c);

  // Audio from the source, interleaved stereo. Drops the oldest when full.
  void pushAudio(const int16_t* interleaved, size_t frames);
  // At time `now` (seconds, monotonic): runs at most one transfer if due.
  Result poll(double now);
  // The transport lost its connection (host sockets): forget the peer.
  void linkLost();

  // Queues a setting. Single producer: call from ONE task only (today the
  // ESP32's httpd task; a second caller, e.g. a serial console, needs its
  // own queue or a lock). False if the hand-off queue is full or invalid.
  bool set(const Setting& s);
  // Settings in batches the peer acked (a setting it then answered Busy for
  // is counted and re-sent, so it can count twice), and settings not yet
  // put in a batch. Read from another task they are approximate (display).
  uint32_t settingsAcked() const { return settingsAcked_; }
  size_t settingsPending() const;

  // Queues a MIDI event for the Teensy's synth. Single producer, like set()
  // (it may be the same task as set()). False if the queue is full or the
  // event is invalid.
  bool sendMidi(const Midi& e);
  // Events in batches the peer acked, and events dropped (link down, peer
  // reset, or note-ons the peer was too busy for). Approximate from other tasks.
  uint32_t midiAcked() const { return midiAcked_; }
  uint32_t midiDropped() const { return midiDropped_; }

  // ---- Teensy firmware update.
  enum class FwPhase : uint8_t {
    None,
    Sending,     // fw.begin, fw.data, fw.commit going out
    Installing,  // commit acked: the Teensy copies the image and reboots
    Done,        // the Teensy came back (new handshake)
    Failed,      // see fwFailure()
  };
  // Reads n bytes of the image at offset into out. Called from poll().
  using FwRead = bool (*)(uint32_t offset, uint8_t* out, size_t n, void* ctx);
  static constexpr double kFwInstallTimeoutSec = 60.0;
  // Starts an update. Call from the poll() task, not another one. False
  // (and phase Failed) if one is running, no Teensy is linked, or it has
  // no updater.
  bool startFirmware(uint32_t size, uint32_t crc, FwRead read, void* ctx);
  // Readable from another task (display): phase, bytes the Teensy acked,
  // and why it failed.
  FwPhase fwPhase() const { return fwPhase_.load(std::memory_order_acquire); }
  uint32_t fwAcked() const { return fwAcked_.load(std::memory_order_relaxed); }
  uint32_t fwSize() const { return fwSize_; }
  const char* fwFailure() const { return fwFailure_; }

  bool linked() const { return peerHello_; }
  bool versionMismatch() const { return versionMismatch_; }
  size_t held() const { return holdSize_; }
  const Stats& stats() const { return stats_; }
  const msg::Hello& peer() const { return peer_; }
  const msg::EngineStats* peerStats() const { return haveStats_ ? &peerStats_ : nullptr; }

  // Link test (Config::linkTest).
  uint32_t linkTestSent() const { return testSent_; }
  const msg::LinkTestCounters& linkTestReceived() const { return testRx_; }  // ours, from the slave's link.test
  const msg::LinkTestCounters* linkTestReport() const { return haveTestReport_ ? &testReport_ : nullptr; }
  // Clears our counters and forgets the slave's last report (between clock
  // steps). The slave's counters run on; compare reports, not absolutes.
  void resetLinkTest();

 private:
  void log(const char* fmt, ...);
  void holdPop(size_t n);
  size_t holdPeek(int16_t* out, size_t n) const;
  void handleReply(double now, size_t sentNow);
  Result pollLinkTest(double now);
  void drainSettings();
  void markAllPending();
  size_t buildBatch(uint8_t* out);  // the next batch's messages; 0 = nothing to send

  // Slots for coalescing: synth ids 1..13, fx ids 1..5, engine source/gain/tone.
  static constexpr int kSynthSlots = 14, kFxSlots = 6;
  enum EngineSlot { kSlotSource, kSlotGain, kSlotTone, kEngineSlots };
  struct Slot {
    bool set = false;      // a value has been given (re-sent after handshakes)
    bool pending = false;  // not yet put in a batch (cleared when sent, not when acked)
    msg::Param p;
  };
  Slot synth_[kSynthSlots], fx_[kFxSlots], engine_[kEngineSlots];
  Slot* slotFor(const Setting& s);

  // Single-producer / single-consumer hand-off from set() to poll().
  static constexpr uint32_t kSetQueue = 32;
  Setting setQ_[kSetQueue];
  std::atomic<uint32_t> setHead_{0}, setTail_{0};
  uint32_t settingsInBatch_ = 0, settingsAcked_ = 0;

  // MIDI: hand-off queue from sendMidi(), the batch in flight's events (for
  // Busy), and note-offs to re-send first.
  static constexpr uint32_t kMidiQueue = 256;
  static constexpr size_t kMidiPerBatch = 60;  // 4 + 60 * 4 bytes, within the 256-byte batch
  Midi midiQ_[kMidiQueue];
  std::atomic<uint32_t> midiHead_{0}, midiTail_{0};
  Midi midiInBatch_[kMidiPerBatch];
  size_t midiInBatchN_ = 0;
  Midi midiRetry_[kMidiPerBatch];
  size_t midiRetryN_ = 0;
  std::atomic<uint32_t> midiAcked_{0}, midiDropped_{0};
  bool midiWaiting() const {
    return midiRetryN_ > 0 || midiHead_.load(std::memory_order_acquire) != midiTail_.load(std::memory_order_relaxed);
  }
  void dropQueuedMidi();

  MasterTransport& t_;
  Config cfg_;
  size_t holdHead_ = 0, holdSize_ = 0;

  uint16_t seq_ = 0;
  bool peerHello_ = false;
  bool versionMismatch_ = false;
  msg::Hello peer_;
  msg::EngineStats peerStats_;
  bool haveStats_ = false;
  int64_t creditEst_ = 0;      // free frames in the Teensy fifo, as far as we know
  double lastXfer_ = -1;
  double lastGood_ = 0;        // last reply with a good CRC
  int32_t lastReplySeq_ = -1;  // a repeat means a backstop re-send: stale credit
  uint32_t lastHelloXfer_ = 0; // transfer that last carried our link.hello

  uint8_t batch_[kMaxPayload];
  size_t batchBytes_ = 0;      // 0: no batch in flight
  uint16_t batchSeq_ = 0;      // rseq of the batch in flight / last sent
  bool streamStartPending_ = false;

  uint8_t payload_[kMaxPayload];
  uint8_t tx_[kTransferSize];
  uint8_t rx_[kTransferSize];
  int16_t audio_[2 * 249];
  Stats stats_;

  void fwFail(const char* why);
  size_t buildFwBatch(uint8_t* out);
  std::atomic<FwPhase> fwPhase_{FwPhase::None};
  std::atomic<uint32_t> fwAcked_{0};
  uint32_t fwSize_ = 0, fwCrc_ = 0, fwNext_ = 0, fwInBatchEnd_ = 0;
  bool fwBeginSent_ = false, fwCommitSent_ = false, fwCommitInBatch_ = false;
  double fwInstallStart_ = 0;
  FwRead fwRead_ = nullptr;
  void* fwCtx_ = nullptr;
  const char* fwFailure_ = "";

  uint32_t testCounter_ = 0, testSent_ = 0;
  msg::LinkTestCounters testRx_;
  msg::LinkTestCounters testReport_;
  bool haveTestReport_ = false;
};

}  // namespace bridge
