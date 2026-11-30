// CRC-32/ISO-HDLC (zlib, Ethernet): poly 0x04C11DB7 reflected (0xEDB88320),
// init and final XOR 0xFFFFFFFF. Check value: crc32("123456789") = 0xCBF43926.
#pragma once

#include <cstddef>
#include <cstdint>

namespace bridge {

// CRC of n bytes. To continue a running CRC, pass the previous result as crc.
uint32_t crc32(const void* data, size_t n, uint32_t crc = 0);

}  // namespace bridge
