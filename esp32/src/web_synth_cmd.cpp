// See web_synth_cmd.h.
#include "web_synth_cmd.h"

#include <cstdio>
#include <cstring>

#include "bridge/master.h"
#include "bridge/settings_text.h"

namespace web_synth {
namespace {

// The status line under the keyboard, as esp32_live's. Read from the
// producer's task while the bridge task runs Master: approximate, display only.
void status(const bridge::Master* m, char* out, size_t cap) {
  if (!m) {
    std::snprintf(out, cap, "bridge: not running (link test build?)");
  } else if (m->versionMismatch()) {
    std::snprintf(out, cap, "bridge: VERSION MISMATCH with the Teensy; flash both");
  } else if (!m->linked()) {
    std::snprintf(out, cap, "bridge: no Teensy yet (link down); settings go out after the handshake");
  } else {
    std::snprintf(out, cap, "bridge: linked to \"%.15s\"   transfers %u   settings acked %u   midi acked %u (dropped %u)",
                  m->peer().build, unsigned(m->stats().transfers), unsigned(m->settingsAcked()),
                  unsigned(m->midiAcked()), unsigned(m->midiDropped()));
  }
}

void setting(const char* args, bridge::Master& m, char* reply, size_t cap) {
  char name[24] = {}, values[80] = {};
  const char* sp = std::strchr(args, ' ');
  const size_t nameLen = sp ? size_t(sp - args) : std::strlen(args);
  if (nameLen == 0 || nameLen >= sizeof(name)) {
    std::snprintf(reply, cap, "err %.23s: unknown setting", args);
    return;
  }
  std::memcpy(name, args, nameLen);
  if (sp) std::snprintf(values, sizeof(values), "%s", sp + 1);  // clearadsr has none

  bridge::Master::Setting s;
  const char* err = "";
  if (!bridge::text::parse(name, values, s, err)) std::snprintf(reply, cap, "err %s: %s", name, err);
  else if (!m.set(s)) std::snprintf(reply, cap, "busy %s", name);
}

}  // namespace

void handle(const char* cmd, bridge::Master* m, char* reply, size_t cap) {
  if (cap == 0) return;
  reply[0] = 0;
  if (std::strcmp(cmd, "?") == 0) {
    char line[200];
    status(m, line, sizeof(line));
    std::snprintf(reply, cap, "status %s", line);
    return;
  }
  if (!m) {
    std::snprintf(reply, cap, "err bridge not running");
    return;
  }
  if (std::strncmp(cmd, "set ", 4) == 0) {
    setting(cmd + 4, *m, reply, cap);
    return;
  }

  bridge::Master::Midi e;  // channel 0, as the Mac window's
  unsigned a = 0, b = 0;
  if (std::sscanf(cmd, "on %u %u", &a, &b) == 2 && a < 128 && b < 128) {
    e.type = 0x90, e.data1 = uint8_t(a), e.data2 = uint8_t(b);
  } else if (std::sscanf(cmd, "off %u", &a) == 1 && a < 128) {
    e.type = 0x80, e.data1 = uint8_t(a), e.data2 = 0;
  } else if (std::sscanf(cmd, "cc %u %u", &a, &b) == 2 && a < 128 && b < 128) {
    e.type = 0xB0, e.data1 = uint8_t(a), e.data2 = uint8_t(b);
  } else {
    std::snprintf(reply, cap, "err unknown command");
    return;
  }
  if (!m->sendMidi(e)) std::snprintf(reply, cap, "drop");
}

}  // namespace web_synth
