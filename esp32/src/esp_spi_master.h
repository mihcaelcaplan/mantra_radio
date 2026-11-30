// bridge::MasterTransport on the ESP32's SPI master (VSPI) with DMA, and the
// READY line from the Teensy on a GPIO interrupt (docs/bridge/transport.md).
// Not yet run on hardware.
#pragma once

#include <cstdint>

#include "bridge/transport.h"
#include "driver/spi_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

class EspSpiMaster : public bridge::MasterTransport {
 public:
  struct Pins {
    int sck = 18, mosi = 23, miso = 19, cs = 5;  // VSPI defaults
    int ready = 4;                                // from the Teensy, active high
  };
  static constexpr int kClockHz = 10 * 1000 * 1000;  // see open-questions.md: bench-test the ceiling
  static constexpr int kMode = 0;                    // CPOL 0, CPHA 0; mode 1 is a bench question

  bool begin(const Pins& pins);
  bool transfer(const uint8_t* tx, uint8_t* rx, uint32_t timeoutMs) override;

 private:
  static void readyIsr(void* arg);

  Pins pins_;
  spi_device_handle_t dev_ = nullptr;
  SemaphoreHandle_t readySem_ = nullptr;
  uint8_t* txDma_ = nullptr;  // DMA-capable copies of the 1024-byte buffers
  uint8_t* rxDma_ = nullptr;
};
