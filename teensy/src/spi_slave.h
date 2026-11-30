// The bridge's SlaveTransport on the Teensy 4.1: LPSPI3 (SPI1) as an SPI
// slave with RX and TX DMA, plus the READY line (docs/bridge/transport.md).
//
//   ESP32 VSPI  ->  Teensy 4.1
//   SCK  18     ->  27 (SCK1)
//   MOSI 23     ->  26 (MOSI1; LPSPI3 SDO pad, used as data in, PINCFG 3)
//   MISO 19     <-  1  (MISO1 alt pin; LPSPI3 SDI pad, used as data out)
//   CS   5      ->  0  (CS1 alt pin)
//   READY 4     <-  2  (any GPIO)
//
// How the transport contract (shared/bridge/src/bridge/transport.h) maps:
//  1. arm() copies the reply into the TX DMA buffer, restarts both DMA
//     channels from byte 0, flushes the LPSPI FIFOs, then raises READY.
//     A GPIO interrupt on CS (the pad keeps its LPSPI function; SION lets
//     the GPIO block see it too) lowers READY on the falling edge.
//  2. On the rising edge the ISR flags the transfer done. poll() stops the
//     DMA, counts what arrived, and returns all 1024 bytes, zero-filled past
//     what came in. A short or glitched transfer still comes back.
//  3. poll() also runs the backstop: if READY has been low for 20 ms with
//     no completed transfer and CS is idle (high), it restarts DMA with the
//     same reply and raises READY again.
//  4. The reply in the TX buffer is fixed at arm(), before the master's
//     frame is seen.
// Plus one recovery the contract doesn't name: if the CS interrupt missed
// both edges of a transfer, READY is still high, so neither rule 2 nor the
// backstop would see it. poll() notices RX DMA progress with CS idle and
// READY high for kStrayMs, and treats it as a completed transfer. READY is
// then held low for at least kReadyLowUs before arm() raises it, so the
// master sees the edge it waits for.
// The ISR only moves READY and sets flags; everything else runs in poll()
// and arm(), from loop().
//
// Not yet run on hardware: written to the i.MX RT1062 reference manual and
// the Teensy core's own SPI and DMA code. Bring-up checks, in order:
//  - READY goes high after setup() and low on each CS fall (scope).
//  - With the ESP32 sending link.hello, `?` shows transfers rising and
//    bad frames at 0; then the ESP32 reports "handshake ok".
//  - Data lines: if every frame fails decode, check the PINCFG swap and the
//    SPI mode against the master: serial `m` steps through modes 0-3 live,
//    or build with -D MANTRA_SPI_MODE=n.
//  - CPHA 0 with a 1024-byte frame under one CS: if bytes after the first
//    are wrong, the LPSPI may want CS to toggle per word in CPHA 0 slave
//    mode; try mode 1 on both sides (`m`, then set the ESP32 to match).
//  - Unplug the ESP32 mid-transfer: `?` shows a backstop and READY returns.
#pragma once

#include <Arduino.h>
#include <DMAChannel.h>

#include "bridge/transport.h"

class SpiSlaveTransport : public bridge::SlaveTransport {
 public:
  static constexpr uint8_t kCsPin = 0;
  static constexpr uint8_t kReadyPin = 2;
  // SPI mode 0-3 (bit 1 CPOL, bit 0 CPHA); must match the ESP32 master.
  // The default comes from -D MANTRA_SPI_MODE (0 if unset); setMode()
  // changes it at run time for the bench.
#ifndef MANTRA_SPI_MODE
#define MANTRA_SPI_MODE 0
#endif
  static constexpr uint8_t kDefaultMode = MANTRA_SPI_MODE;
  static_assert(kDefaultMode <= 3, "MANTRA_SPI_MODE is 0..3");

  struct Stats {
    uint32_t transfers = 0;  // completed (CS rose)
    uint32_t short_ = 0;     // fewer than kTransferSize bytes arrived
    uint32_t backstops = 0;  // READY re-raised by rule 3
    uint32_t strays = 0;     // transfers the CS interrupt missed entirely
  };
  static constexpr uint32_t kStrayMs = 2;
  static constexpr uint32_t kReadyLowUs = 20;

  // Pins, LPSPI3 in slave mode, DMA channels. Call once from setup(),
  // before the first arm().
  void begin();

  // Switches SPI mode between transfers. READY drops first; false (mode
  // unchanged) if a transfer is under way or a completed one hasn't been
  // poll()ed yet. Re-arms the same reply, so the link carries on.
  bool setMode(uint8_t mode);
  uint8_t mode() const { return mode_; }

  void arm(const uint8_t* tx) override;
  bool poll(uint8_t* rx) override;

  const Stats& stats() const { return stats_; }
  bool ready() const { return readyHigh_; }

 private:
  static void csIsr();
  void restart();  // DMA from byte 0 of the TX buffer, FIFOs flushed, READY up

  void configure();  // LPSPI3 registers for mode_ (module left enabled)

  uint8_t mode_ = kDefaultMode;
  DMAChannel txDma_;
  DMAChannel rxDma_;
  volatile bool armed_ = false;       // a reply is set up (arm() since the last poll)
  volatile bool readyHigh_ = false;
  volatile bool inTransfer_ = false;  // CS is low
  volatile bool done_ = false;        // CS rose: an RX for poll()
  volatile uint32_t readyLowAtMs_ = 0;
  uint32_t readyLowAtUs_ = 0;  // when poll() lowered READY itself (stray recovery)
  bool forcedLow_ = false;
  uint32_t straySinceMs_ = 0;
  bool straySeen_ = false;
  Stats stats_;
};
