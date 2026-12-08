#include "fw_flash.h"

#include <Arduino.h>
#include <string.h>

// From the Teensy core (cores/teensy4/eeprom.c): program bytes into erased
// flash, erase one 4 KB sector. Both take memory-mapped addresses, turn
// interrupts off while the flash is busy, and turn them back on when done.
// Like all code on the Teensy 4 that isn't FLASHMEM, they run from ITCM RAM,
// and so do memcpy and memcmp, so install() can use them while it
// overwrites the program.
extern "C" void eepromemu_flash_write(void* addr, const void* data, uint32_t len);
extern "C" void eepromemu_flash_erase_sector(void* addr);
extern unsigned long _flashimagelen;  // linker: bytes of the running program

uint32_t FlashFirmwareStore::capacity() const {
  // The running program must end below the buffer (it is far smaller).
  const uint32_t programEnd = kFlash + reinterpret_cast<uint32_t>(&_flashimagelen);
  return programEnd <= kBase ? kSize : 0;
}

bool FlashFirmwareStore::eraseSector(uint32_t offset) {
  if (offset % kSector || offset >= kSize) return false;
  eepromemu_flash_erase_sector(reinterpret_cast<void*>(kBase + offset));
  const uint32_t* p = reinterpret_cast<const uint32_t*>(kBase + offset);
  for (uint32_t i = 0; i < kSector / 4; ++i)
    if (p[i] != 0xFFFFFFFFu) return false;
  return true;
}

bool FlashFirmwareStore::write(uint32_t offset, const uint8_t* data, size_t n) {
  if (offset > kSize || n > kSize - offset) return false;
  const uint32_t start = kBase + offset;
  for (size_t done = 0; done < n;) {
    const uint32_t addr = start + done;
    size_t len = kPage - (addr % kPage);  // to the end of this page
    if (len > n - done) len = n - done;
    eepromemu_flash_write(reinterpret_cast<void*>(addr), data + done, len);
    done += len;
  }
  return memcmp(reinterpret_cast<const void*>(start), data, n) == 0;
}

// Runs from RAM with every interrupt source off: the flash routines
// re-enable interrupts after each operation, and no handler may run code or
// read data from flash while it is half old program, half new.
FASTRUN void FlashFirmwareStore::install(uint32_t size) {
  __disable_irq();
  SYST_CSR = 0;  // SysTick
  volatile uint32_t* icer = &NVIC_ICER0;
  for (int i = 0; i < 8; ++i) icer[i] = 0xFFFFFFFFu;  // every NVIC interrupt
  SCB_ICSR = SCB_ICSR_PENDSTCLR | SCB_ICSR_PENDSVCLR;

  static uint8_t page[kPage];  // the source can't be read while the flash is busy
  for (uint32_t off = 0; off < size; off += kSector) {
    uint8_t* dst = reinterpret_cast<uint8_t*>(kFlash + off);
    const uint8_t* src = reinterpret_cast<const uint8_t*>(kBase + off);
    const uint32_t n = size - off < kSector ? size - off : kSector;
    if (memcmp(dst, src, n) == 0) continue;  // unchanged sector
    eepromemu_flash_erase_sector(dst);
    for (uint32_t p = 0; p < n; p += kPage) {
      const uint32_t len = n - p < kPage ? n - p : kPage;
      memcpy(page, src + p, len);
      bool blank = true;
      for (uint32_t i = 0; i < len && blank; ++i) blank = page[i] == 0xFF;
      if (!blank) eepromemu_flash_write(dst + p, page, len);
    }
  }
  SCB_AIRCR = 0x05FA0004;  // system reset: boot the new program
  for (;;) {
  }
}
