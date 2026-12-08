// bridge::MasterTransport on the ESP32's SPI master (VSPI) with DMA, and the
// READY line from the Teensy on a GPIO interrupt (docs/bridge/transport.md).
#pragma once

#include <cstdint>

#include "bridge/transport.h"
#include "bridge_pins.h"  // generated from pins.json
#include "driver/spi_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

class EspSpiMaster : public bridge::MasterTransport {
 public:
  struct Pins {
    int sck = BRIDGE_PIN_SCK, mosi = BRIDGE_PIN_MOSI, miso = BRIDGE_PIN_MISO, cs = BRIDGE_PIN_CS;
    int ready = BRIDGE_PIN_READY;  // from the Teensy, active high
  };
  static constexpr int kClockHz = 10 * 1000 * 1000;  // see open-questions.md: bench-test the ceiling
#ifdef BRIDGE_SPI_MODE
  static constexpr int kMode = BRIDGE_SPI_MODE;      // set by the pio env (esp32dev_linktest_mode1)
#else
  static constexpr int kMode = 0;                    // CPOL 0, CPHA 0; mode 1 is a bench question
#endif

  bool begin(const Pins& pins, int clockHz = kClockHz);
  // Re-adds the device at a new SCK rate, between transfers (link test).
  bool setClock(int clockHz);
  int clockHz() const { return clockHz_; }
  bool transfer(const uint8_t* tx, uint8_t* rx, uint32_t timeoutMs) override;

 private:
  static void readyIsr(void* arg);
  bool addDevice();

  Pins pins_;
  spi_device_handle_t dev_ = nullptr;
  int clockHz_ = kClockHz;
  SemaphoreHandle_t readySem_ = nullptr;
  uint8_t* txDma_ = nullptr;  // DMA-capable copies of the 1024-byte buffers
  uint8_t* rxDma_ = nullptr;
};
