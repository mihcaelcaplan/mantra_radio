// Minimal WAV reader: 16-bit PCM, mono or stereo, 44.1 kHz. Mono is copied
// to both channels. Output is interleaved stereo.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace wav {

inline bool load(const std::string& path, std::vector<int16_t>& out, std::string& err) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) { err = "can't open"; return false; }
  std::vector<uint8_t> d;
  uint8_t buf[65536];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) d.insert(d.end(), buf, buf + n);
  std::fclose(f);

  auto u16 = [&](size_t o) { return uint16_t(d[o] | (d[o + 1] << 8)); };
  auto u32 = [&](size_t o) { return uint32_t(d[o]) | (uint32_t(d[o + 1]) << 8) | (uint32_t(d[o + 2]) << 16) | (uint32_t(d[o + 3]) << 24); };
  if (d.size() < 12 || std::memcmp(d.data(), "RIFF", 4) || std::memcmp(d.data() + 8, "WAVE", 4)) {
    err = "not a RIFF/WAVE file";
    return false;
  }
  uint16_t fmt = 0, ch = 0, bits = 0;
  uint32_t rate = 0;
  size_t pos = 12;
  while (pos + 8 <= d.size()) {
    uint32_t len = u32(pos + 4);
    size_t body = pos + 8;
    if (body + len > d.size()) len = static_cast<uint32_t>(d.size() - body);
    if (!std::memcmp(d.data() + pos, "fmt ", 4) && len >= 16) {
      fmt = u16(body);
      ch = u16(body + 2);
      rate = u32(body + 4);
      bits = u16(body + 14);
    } else if (!std::memcmp(d.data() + pos, "data", 4)) {
      if (fmt != 1 || bits != 16 || (ch != 1 && ch != 2)) { err = "need 16-bit PCM, mono or stereo"; return false; }
      if (rate != 44100) { err = "need 44.1 kHz (got " + std::to_string(rate) + ")"; return false; }
      size_t frames = len / (2 * ch);
      out.resize(2 * frames);
      for (size_t i = 0; i < frames; ++i) {
        int16_t l = int16_t(u16(body + i * 2 * ch));
        int16_t r = ch == 2 ? int16_t(u16(body + i * 4 + 2)) : l;
        out[2 * i] = l;
        out[2 * i + 1] = r;
      }
      if (frames == 0) { err = "no audio"; return false; }
      return true;
    }
    pos = body + len + (len & 1);
  }
  err = "no data chunk";
  return false;
}

}  // namespace wav
