#include "spi_slave.h"

#include <SPI.h>
#include <string.h>

using bridge::kTransferSize;

namespace {
// DMA buffers in RAM2 (OCRAM), 32-byte aligned for the cache maintenance.
DMAMEM uint8_t txBuf[kTransferSize] __attribute__((aligned(32)));
DMAMEM uint8_t rxBuf[kTransferSize] __attribute__((aligned(32)));

SpiSlaveTransport* instance = nullptr;
}  // namespace

void SpiSlaveTransport::begin() {
  instance = this;

  pinMode(kReadyPin, OUTPUT);
  digitalWriteFast(kReadyPin, LOW);  // READY stays low until the first arm()

  // Clock gate, pin mux and input daisy chains for SCK 27, MOSI 26, MISO 1.
  SPI1.setMISO(1);
  SPI1.begin();

  // CS: a both-edges GPIO interrupt first (this sets the pad to GPIO), then
  // hand the pad back to LPSPI3 PCS0 with SION (setCS() writes 7 | 0x10), so
  // the GPIO block keeps seeing it. Pull-up: CS idles high with no master.
  attachInterrupt(kCsPin, csIsr, CHANGE);
  SPI1.setCS(kCsPin);
  IOMUXC_LPSPI3_PCS0_SELECT_INPUT = 0;  // PCS0 from pin 0 (GPIO_AD_B0_03)
  *portControlRegister(kCsPin) =
      IOMUXC_PAD_PKE | IOMUXC_PAD_PUE | IOMUXC_PAD_PUS(3) | IOMUXC_PAD_HYS;

  // LPSPI3 as a slave. PINCFG 3 swaps the data pins: SOUT (pin 26, wired to
  // the master's MOSI) is the input, SIN (pin 1, to the master's MISO) the
  // output. OUTCFG tri-states the output while CS is high.
  configure();

  txDma_.begin(true);
  txDma_.disableOnCompletion();
  txDma_.triggerAtHardwareEvent(DMAMUX_SOURCE_LPSPI3_TX);
  rxDma_.begin(true);
  rxDma_.disableOnCompletion();
  rxDma_.triggerAtHardwareEvent(DMAMUX_SOURCE_LPSPI3_RX);
}

void SpiSlaveTransport::configure() {
  LPSPI3_CR = LPSPI_CR_RST;
  LPSPI3_CR = 0;
  LPSPI3_CFGR1 = LPSPI_CFGR1_PINCFG(3) | LPSPI_CFGR1_OUTCFG;
  LPSPI3_TCR = LPSPI_TCR_FRAMESZ(7) | ((mode_ & 2) ? LPSPI_TCR_CPOL : 0) | ((mode_ & 1) ? LPSPI_TCR_CPHA : 0);
  LPSPI3_FCR = LPSPI_FCR_TXWATER(15) | LPSPI_FCR_RXWATER(0);  // keep TX full, drain RX at once
  LPSPI3_DER = LPSPI_DER_TDDE | LPSPI_DER_RDDE;
  LPSPI3_CR = LPSPI_CR_MEN;
}

bool SpiSlaveTransport::setMode(uint8_t mode) {
  if (mode > 3) return false;
  // Drop READY first, so the master can't start a transfer between the CS
  // check and the reset below. Refuse if a transfer is under way, or one has
  // completed but poll() hasn't returned it yet (rule 2: never lose an RX).
  __disable_irq();
  if (done_ || digitalReadFast(kCsPin) == LOW) {
    __enable_irq();
    return false;
  }
  digitalWriteFast(kReadyPin, LOW);
  readyHigh_ = false;
  readyLowAtMs_ = millis();
  __enable_irq();
  forcedLow_ = true;  // restart() holds READY low long enough for the master to see the edge
  readyLowAtUs_ = micros();
  if (digitalReadFast(kCsPin) == LOW) return false;  // the master was already starting: let it finish
  txDma_.disable();
  rxDma_.disable();
  mode_ = mode;
  configure();             // TCR is only safe to change with the module reset
  if (armed_) restart();   // same reply, fresh DMA, READY up again
  return true;
}

void SpiSlaveTransport::csIsr() {
  SpiSlaveTransport* s = instance;
  digitalWriteFast(kReadyPin, LOW);  // either edge: a transfer has started or ended
  s->readyHigh_ = false;
  if (digitalReadFast(kCsPin) == LOW) {
    s->inTransfer_ = true;
    s->readyLowAtMs_ = millis();
  } else {
    // Rule 2: every transfer completes an RX. A falling edge we missed
    // (glitch, or both edges in one interrupt) still lands here.
    s->inTransfer_ = false;
    if (s->armed_) s->done_ = true;
  }
}

void SpiSlaveTransport::restart() {
  txDma_.disable();
  rxDma_.disable();
  LPSPI3_CR = LPSPI_CR_MEN | LPSPI_CR_RTF | LPSPI_CR_RRF;  // flush both FIFOs
  LPSPI3_SR = 0x3F00;                                      // clear status flags (w1c)

  txDma_.sourceBuffer(txBuf, kTransferSize);
  txDma_.destination((volatile uint8_t&)LPSPI3_TDR);
  rxDma_.source((volatile uint8_t&)LPSPI3_RDR);
  rxDma_.destinationBuffer(rxBuf, kTransferSize);
  txDma_.clearComplete();
  rxDma_.clearComplete();
  arm_dcache_delete(rxBuf, kTransferSize);  // no stale lines over what DMA writes
  rxDma_.enable();
  txDma_.enable();  // fills the TX FIFO now, before CS falls

  // After a stray recovery, make sure the low pulse on READY is long enough
  // for the master to see (it waits for low, then high).
  if (forcedLow_) {
    while (micros() - readyLowAtUs_ < kReadyLowUs) {}
    forcedLow_ = false;
  }
  straySeen_ = false;

  __disable_irq();
  done_ = false;
  inTransfer_ = false;
  armed_ = true;
  readyHigh_ = true;
  digitalWriteFast(kReadyPin, HIGH);  // rule 1: the only place READY goes high
  __enable_irq();
}

void SpiSlaveTransport::arm(const uint8_t* tx) {
  memcpy(txBuf, tx, kTransferSize);
  arm_dcache_flush(txBuf, kTransferSize);  // DMA reads RAM, not the cache
  restart();
}

bool SpiSlaveTransport::poll(uint8_t* rx) {
  // Stray transfer: the RX DMA moved, CS is idle, yet READY is still high,
  // so the CS interrupt saw neither edge. Wait kStrayMs (a rising-edge
  // interrupt that is merely late will have run by then), then treat it as
  // done.
  if (!done_ && readyHigh_ && armed_ && digitalReadFast(kCsPin) == HIGH &&
      (rxDma_.complete() || rxDma_.TCD->CITER < kTransferSize)) {
    const uint32_t now = millis();
    if (!straySeen_) {
      straySeen_ = true;
      straySinceMs_ = now;
    } else if (now - straySinceMs_ >= kStrayMs) {
      __disable_irq();
      if (readyHigh_ && !done_) {
        digitalWriteFast(kReadyPin, LOW);
        readyHigh_ = false;
        done_ = true;
        forcedLow_ = true;
        readyLowAtUs_ = micros();
        stats_.strays++;
      }
      __enable_irq();
    }
  }

  if (done_) {
    // Let the last bytes leave the RX FIFO for the DMA before counting
    // (RXCOUNT is FSR bits 20:16; RXWATER 0 drains it within microseconds).
    for (int i = 0; i < 1000 && ((LPSPI3_FSR >> 16) & 0x1F) != 0 && !rxDma_.complete(); ++i) {
    }
    txDma_.disable();
    rxDma_.disable();
    // Bytes that arrived: all of them if the major loop finished, else what
    // the channel's current iteration count says is left.
    size_t got = rxDma_.complete() ? kTransferSize : kTransferSize - rxDma_.TCD->CITER;
    if (got > kTransferSize) got = 0;
    arm_dcache_delete(rxBuf, kTransferSize);  // read what DMA wrote, not the cache
    memcpy(rx, rxBuf, got);
    memset(rx + got, 0, kTransferSize - got);
    __disable_irq();
    done_ = false;
    armed_ = false;  // the next arm() sets up the next reply
    __enable_irq();
    stats_.transfers++;
    if (got < kTransferSize) stats_.short_++;
    return true;
  }

  // Rule 3, the backstop: a transfer started (READY fell) but never
  // finished as far as we saw, and CS is idle now. Offer the same reply again.
  // Judge by the CS level, not inTransfer_: a missed rising edge leaves
  // that flag stuck, which is exactly the case this is for.
  if (armed_ && !readyHigh_ && digitalReadFast(kCsPin) == HIGH &&
      millis() - readyLowAtMs_ >= bridge::kRearmBackstopMs) {
    stats_.backstops++;
    restart();
  }
  return false;
}
