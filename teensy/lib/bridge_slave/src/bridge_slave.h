// The Teensy side of the bridge, above the Transport (docs/bridge.md):
// decodes what the ESP32 sends, applies it to the engine and synth, and
// builds each reply.
//
// Plain C++. The board (src/main.cpp, SPI slave) and the host sim
// (host/main.cpp, socket or loopback) run this same code; anything
// hardware-specific comes in through BridgePlatform.
//
// Runs in loop(), never in an interrupt (docs/bridge/teensy-dispatcher.md):
//   setup(): slave.begin();          // arms the first reply (link.hello)
//   loop():  slave.service();        // poll; if a transfer came in, dispatch
//                                    // it and arm the next reply
// service() never blocks, allocates or prints.
#pragma once

#include <cstddef>
#include <cstdint>

#include "bridge/frame.h"
#include "bridge/link_test.h"
#include "bridge/message.h"
#include "bridge/protocol.h"
#include "bridge/transport.h"
#include "engine.h"
#include "synth_source.h"

// One synth.param or fx.param (msg::kSynthParam / kFxParam) applied to the
// synth through its main-loop setters. The dispatcher uses it, and so can
// anything else holding settings in wire form (the host's teensy_live).
enum class ParamResult : uint8_t {
  Ok,
  Busy,  // the settings queue was full: nothing applied
  Bad,   // unknown type or id, a value that isn't finite or is out of range
};
ParamResult applyParam(SynthSource& synth, uint8_t type, const bridge::msg::Param& p);

// What the dispatcher needs from the board.
class BridgePlatform {
 public:
  virtual ~BridgePlatform() = default;
  // Brackets Engine setters and stats reads: AudioNoInterrupts() and
  // AudioInterrupts() on the Teensy. Nothing on host, where the sim renders
  // in the same thread.
  virtual void lockAudio() {}
  virtual void unlockAudio() {}
  virtual uint32_t millis() = 0;
  virtual float cpuPercent() { return 0.0f; }  // AudioProcessorUsageMax()
  // Host sims on virtual time only: the master's clock (msg::kSimClock, in
  // samples), called before the frame's other messages are applied. Never
  // sent on the real link; nothing to do on the board.
  virtual void simClock(uint64_t samples) { (void)samples; }
};

// Where a firmware update (fw.* messages) is written: on the board a buffer
// in the upper half of the Teensy's flash (src/fw_flash.cpp), in tests RAM.
class FirmwareStore {
 public:
  static constexpr uint32_t kSector = 4096;
  virtual ~FirmwareStore() = default;
  virtual uint32_t capacity() const = 0;  // largest image, a multiple of kSector
  // Erase the sector at offset (a multiple of kSector). May block for tens
  // of ms with interrupts off on the board.
  virtual bool eraseSector(uint32_t offset) = 0;
  // Write into erased space and read it back. False if it reads back wrong.
  virtual bool write(uint32_t offset, const uint8_t* data, size_t n) = 0;
  virtual const uint8_t* data() const = 0;  // the buffer, for the checks
  // Copy the first `size` bytes over the running program and reboot. Never
  // returns on the board.
  virtual void install(uint32_t size) = 0;
};

class BridgeSlave {
 public:
  static constexpr uint32_t kStatsPeriodMs = 100;
  // Our link.error batch is capped (32 errors) so link.hello and telemetry
  // always fit beside it in a reply. Errors past the cap are counted in
  // Stats::errorsDropped.
  static constexpr size_t kMaxErrorBatch = 256;

  // Counters for the serial `?` and tests. All wrap.
  struct Stats {
    uint32_t transfers = 0;     // poll() returned a frame
    uint32_t badFrames = 0;     // failed decode (CRC, magic, length, short)
    uint32_t lostFrames = 0;    // gaps in the master's seq
    uint32_t batches = 0;       // reliable batches applied
    uint32_t duplicates = 0;    // batches seen again (our ack was lost)
    uint32_t resets = 0;        // unexpected rseq: asked the master to re-handshake
    uint32_t handshakes = 0;    // link.hello received
    uint32_t versionErrors = 0; // frames from another major version
    uint32_t badMessages = 0;   // sent link.error 2
    uint32_t busy = 0;          // sent link.error 3
    uint32_t errorsDropped = 0; // link.error that didn't fit the next batch
    uint32_t audioFrames = 0;   // pushed into the fifo
    uint32_t audioDropped = 0;  // didn't fit the fifo
    uint32_t midiEvents = 0;    // posted to the synth
  };

  // Delay between accepting fw.commit and installing, so the reply that
  // acks it and says "installing" goes out first.
  static constexpr uint32_t kInstallDelayMs = 20;

  BridgeSlave(bridge::SlaveTransport& link, Engine& engine, SynthSource& synth, BridgePlatform& platform,
              const char* build);

  // Enables firmware updates (fw.*, caps bit kCapFwUpdate). Call before
  // begin(). Without a store, fw.* messages get link.error 2.
  void setFirmwareStore(FirmwareStore* store) { fw_ = store; }
  const bridge::msg::FwStatus& firmwareStatus() const { return fwStatus_; }

  void begin();     // setup(): arm the first reply
  bool service();   // loop(): true if a transfer was handled

  // The master's link.hello has come and the handshake is done.
  bool linked() const { return linked_; }

  // Bench bring-up (link.test, protocol.h): the master's first link.test
  // switches to test mode until its next link.hello. In test mode every
  // reply is only link.test_report plus our own full-width link.test.
  bool linkTestActive() const { return linkTest_.active(); }
  const bridge::msg::LinkTestCounters& linkTest() const { return linkTest_.counters(); }
  const Stats& stats() const { return stats_; }

 private:
  void dispatch(const bridge::Header& h, const uint8_t* payload);
  void apply(const bridge::Message& m);  // one message the frame lets through
  void applyStreamControl(const bridge::Message& m);
  void applyMidi(const bridge::Message& m);
  void applyEngine(const bridge::Message& m);
  void applySynthParam(const bridge::Message& m);
  void applyFxParam(const bridge::Message& m);
  void applyVoice(const bridge::Message& m);
  void applyFirmware(const bridge::Message& m);
  void fwFail(uint8_t error);
  void error(uint8_t code, uint8_t type);  // queued for the next batch
  void resetBatches();
  void buildReply();

  bridge::SlaveTransport& link_;
  Engine& engine_;
  SynthSource& synth_;
  BridgePlatform& platform_;
  char build_[16] = {};

  uint8_t rx_[bridge::kTransferSize];
  uint8_t tx_[bridge::kTransferSize];  // the reply, built in place

  // Our reliable batch (link.error only): in flight until the master's rack
  // matches, while new errors collect in pending_.
  uint8_t batch_[kMaxErrorBatch];
  size_t batchLen_ = 0;
  uint8_t pending_[kMaxErrorBatch];
  bridge::MessageWriter pendingW_{pending_, kMaxErrorBatch};
  uint16_t txRseq_ = 0;  // our last batch number; 0 = none yet

  uint16_t rxAccepted_ = 0;  // the master's last batch we applied (our rack)
  uint16_t batchRseq_ = 0;   // the batch being applied, for link.error
  uint16_t seq_ = 0;
  uint16_t lastMasterSeq_ = 0;
  bool haveMasterSeq_ = false;

  bool linked_ = false;
  bool helloDue_ = true;        // our link.hello goes in the next reply
  bool versionErrorDue_ = false;
  bool statsDue_ = false;
  uint32_t nextStatsMs_ = 0;
  uint16_t crcErrors_ = 0;

  bool streaming_ = false;  // stream.control start; stop restores saved_
  Engine::Source saved_ = Engine::Source::Silence;

  FirmwareStore* fw_ = nullptr;
  bridge::msg::FwStatus fwStatus_;
  uint32_t fwCrc_ = 0;
  uint32_t fwErased_ = 0;  // bytes from 0 erased so far (whole sectors)
  bool fwInstallDue_ = false;
  uint32_t fwInstallAt_ = 0;

  bridge::LinkTestResponder linkTest_;
  Stats stats_;
};
