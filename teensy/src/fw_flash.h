// Teensy 4.1 flash as the FirmwareStore for updates through the ESP32
// (fw.* messages, docs/bridge/messages.md).
//
// The new image is written to a buffer in the upper half of the 8 MB flash,
// checked by the dispatcher, then install() copies it over the program at
// address 0 and resets, as FlasherX does. A power cut during that copy
// (a second or two) leaves a Teensy that needs USB and the Program button.
//
// Flash layout:
//   0x60000000  the running program (_flashimagelen bytes)
//   0x60400000  update buffer, 3 MB (kBase, kSize)
//   0x607C0000  EEPROM emulation and the restore program: untouched
#pragma once

#include "bridge_slave.h"

class FlashFirmwareStore : public FirmwareStore {
 public:
  static constexpr uint32_t kFlash = 0x60000000;
  static constexpr uint32_t kBase = 0x60400000;
  static constexpr uint32_t kSize = 0x300000;
  static constexpr uint32_t kPage = 256;  // program operations stay within one page

  uint32_t capacity() const override;
  bool eraseSector(uint32_t offset) override;
  bool write(uint32_t offset, const uint8_t* data, size_t n) override;
  const uint8_t* data() const override { return reinterpret_cast<const uint8_t*>(kBase); }
  void install(uint32_t size) override;  // never returns
};
