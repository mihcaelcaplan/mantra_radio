#include "esp_spi_master.h"

#include <cstring>

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

namespace {
const char* TAG = "spi_master";
}

void IRAM_ATTR EspSpiMaster::readyIsr(void* arg) {
  auto* self = static_cast<EspSpiMaster*>(arg);
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(self->readySem_, &woken);
  if (woken) portYIELD_FROM_ISR();
}

bool EspSpiMaster::addDevice() {
  spi_device_interface_config_t dev = {};
  dev.mode = kMode;
  dev.clock_speed_hz = clockHz_;
  dev.spics_io_num = pins_.cs;  // CS low for exactly one transfer
  dev.queue_size = 1;
  esp_err_t err = spi_bus_add_device(SPI3_HOST, &dev, &dev_);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "spi_bus_add_device: %s", esp_err_to_name(err));
    dev_ = nullptr;
    return false;
  }
  return true;
}

bool EspSpiMaster::setClock(int clockHz) {
  if (dev_) spi_bus_remove_device(dev_);
  dev_ = nullptr;
  clockHz_ = clockHz;
  return addDevice();
}

bool EspSpiMaster::begin(const Pins& pins, int clockHz) {
  pins_ = pins;
  clockHz_ = clockHz;

  txDma_ = static_cast<uint8_t*>(heap_caps_malloc(bridge::kTransferSize, MALLOC_CAP_DMA));
  rxDma_ = static_cast<uint8_t*>(heap_caps_malloc(bridge::kTransferSize, MALLOC_CAP_DMA));
  readySem_ = xSemaphoreCreateBinary();
  if (!txDma_ || !rxDma_ || !readySem_) {
    ESP_LOGE(TAG, "out of memory");
    return false;
  }

  spi_bus_config_t bus = {};
  bus.mosi_io_num = pins.mosi;
  bus.miso_io_num = pins.miso;
  bus.sclk_io_num = pins.sck;
  bus.quadwp_io_num = -1;
  bus.quadhd_io_num = -1;
  bus.max_transfer_sz = bridge::kTransferSize;
  esp_err_t err = spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO);  // VSPI; DMA for 1 KB transfers
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "spi_bus_initialize: %s", esp_err_to_name(err));
    return false;
  }

  if (!addDevice()) return false;

  gpio_config_t io = {};
  io.pin_bit_mask = 1ULL << pins.ready;
  io.mode = GPIO_MODE_INPUT;
  io.pull_down_en = GPIO_PULLDOWN_ENABLE;  // READY reads low while the Teensy is absent
  io.intr_type = GPIO_INTR_POSEDGE;
  gpio_config(&io);
  err = gpio_install_isr_service(0);
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {  // already installed is fine
    ESP_LOGE(TAG, "gpio_install_isr_service: %s", esp_err_to_name(err));
    return false;
  }
  gpio_isr_handler_add(static_cast<gpio_num_t>(pins.ready), readyIsr, this);

  ESP_LOGI(TAG, "VSPI master: %d Hz, mode %d, SCK %d MOSI %d MISO %d CS %d READY %d", clockHz_, kMode, pins.sck,
           pins.mosi, pins.miso, pins.cs, pins.ready);
  return true;
}

bool EspSpiMaster::transfer(const uint8_t* tx, uint8_t* rx, uint32_t timeoutMs) {
  if (!dev_) return false;
  // READY (transport.md rule 1): the Teensy raises it in arm() and drops it
  // when CS falls, so after the previous transfer it is low until a fresh
  // reply is armed. Clear any old edge, then go if READY is already high,
  // else wait for the rising edge.
  xSemaphoreTake(readySem_, 0);
  const gpio_num_t ready = static_cast<gpio_num_t>(pins_.ready);
  if (!gpio_get_level(ready)) {
    TickType_t wait = pdMS_TO_TICKS(timeoutMs);
    if (wait == 0) wait = 1;
    if (xSemaphoreTake(readySem_, wait) != pdTRUE && !gpio_get_level(ready)) return false;
  }

  std::memcpy(txDma_, tx, bridge::kTransferSize);
  spi_transaction_t t = {};
  t.length = bridge::kTransferSize * 8;
  t.rxlength = bridge::kTransferSize * 8;
  t.tx_buffer = txDma_;
  t.rx_buffer = rxDma_;
  esp_err_t err = spi_device_polling_transmit(dev_, &t);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "transfer: %s", esp_err_to_name(err));
    return false;
  }
  std::memcpy(rx, rxDma_, bridge::kTransferSize);
  return true;
}
