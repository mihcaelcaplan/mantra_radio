// In-memory Transport for host builds and tests: both ends in one object,
// transfers happen synchronously in the master's thread.
//
// Behaves like the SPI link in the ways the protocol depends on:
//  - transfer() fails (as a READY timeout) unless the slave has armed a
//    reply since the last transfer;
//  - the slave's reply is whatever it armed before the transfer, so replies
//    lag by one transfer;
//  - a second transfer before the slave poll()s overwrites the first
//    (counted in overruns), like a single RX buffer;
//  - every transfer completes an RX for the slave, even a dropped one (it
//    arrives as zeros, like a truncated DMA), so poll() always has
//    something and the dispatcher's arm-after-poll loop can't stall.
// Fault hooks corrupt or drop transfers to exercise error handling.
#pragma once

#include <cstddef>
#include <cstdint>

#include "bridge/transport.h"

namespace bridge {

class LoopbackLink {
 public:
  enum class Dir : uint8_t { MasterToSlave, SlaveToMaster };
  // Called on each transfer's bytes before delivery; may modify them.
  // Return false to drop the transfer in that direction: the receiver gets
  // zeros instead (a frame that fails decode), never nothing.
  using Fault = bool (*)(Dir dir, uint8_t* buf, size_t n, uint32_t transfer, void* ctx);

  struct Stats {
    uint32_t transfers = 0;
    uint32_t notReady = 0;  // transfer() with no armed reply
    uint32_t overruns = 0;  // slave hadn't poll()ed the previous transfer
  };

  LoopbackLink();

  MasterTransport& master() { return master_; }
  SlaveTransport& slave() { return slave_; }

  void setFault(Fault f, void* ctx) { fault_ = f; faultCtx_ = ctx; }
  bool ready() const { return ready_; }
  const Stats& stats() const { return stats_; }

 private:
  struct Master : MasterTransport {
    LoopbackLink* link;
    bool transfer(const uint8_t* tx, uint8_t* rx, uint32_t timeoutMs) override;
  };
  struct Slave : SlaveTransport {
    LoopbackLink* link;
    void arm(const uint8_t* tx) override;
    bool poll(uint8_t* rx) override;
  };

  Master master_;
  Slave slave_;
  uint8_t armed_[kTransferSize];   // slave's next reply
  uint8_t toSlave_[kTransferSize]; // last transfer from the master
  bool ready_ = false;
  bool pending_ = false;           // toSlave_ not yet poll()ed
  Fault fault_ = nullptr;
  void* faultCtx_ = nullptr;
  Stats stats_;
};

}  // namespace bridge
