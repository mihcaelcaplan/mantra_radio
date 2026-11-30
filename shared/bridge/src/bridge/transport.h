// Transport: the only part of the bridge that touches hardware
// (docs/bridge.md, "Transport"). Fixed-size, full-duplex transfers of
// kTransferSize bytes; the ESP32 is the master, the Teensy the slave.
//
// The contract (the one place it is stated; the doc points here):
//  1. READY goes high only in SlaveTransport::arm(), after the reply is
//     set up for DMA. It goes low when a transfer starts (CS falls).
//  2. Every transfer that starts completes an RX: when CS rises, the next
//     poll() returns it, even if it is short, truncated or garbage (fill the
//     missing bytes with zeros). It then fails decode() and is counted; the
//     dispatcher re-arms as usual. poll() never silently loses a transfer.
//  3. Backstop: if READY has been low for kRearmBackstopMs with no RX for
//     poll() to return (a transfer the hardware missed entirely), the
//     SlaveTransport re-raises READY with the last armed reply. Resending it
//     is safe: the master dedupes reliable batches by rseq.
//  4. The reply is fixed at arm() time, before the slave sees the master's
//     frame, so replies lag by one transfer.
// With these, the dispatcher's "poll, then arm" loop can't stall.
#pragma once

#include <cstddef>
#include <cstdint>

#include "bridge/frame.h"

namespace bridge {

// ESP32 side.
class MasterTransport {
 public:
  virtual ~MasterTransport() = default;
  // One full-duplex transfer of kTransferSize bytes each way. Waits for
  // READY first. False on timeout (READY never came); rx is then undefined.
  virtual bool transfer(const uint8_t* tx, uint8_t* rx, uint32_t timeoutMs) = 0;
};

constexpr uint32_t kRearmBackstopMs = 20;

// Teensy side. Neither call blocks.
class SlaveTransport {
 public:
  virtual ~SlaveTransport() = default;
  // Copy the reply for the next transfer, set up DMA with it, raise READY.
  // The only place READY goes high.
  virtual void arm(const uint8_t* tx) = 0;
  // If a transfer has completed since the last call, copy what the master
  // sent into rx (kTransferSize bytes, zero-filled if short) and return
  // true. Also runs the READY backstop (rule 3).
  virtual bool poll(uint8_t* rx) = 0;
};

}  // namespace bridge
