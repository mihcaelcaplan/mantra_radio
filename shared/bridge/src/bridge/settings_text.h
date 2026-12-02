// Settings by name: "filter" + "1200,0.3" -> a Master::Setting for
// Master::set(). Used by the ESP32's example HTTP endpoint
// (GET /set?param=filter&v=1200,0.3, esp32/src/bridge_task.cpp; an example,
// not the final control API) and by esp32_sim --set on host. Names,
// arguments and ranges follow docs/bridge/messages.md. Header only.
#pragma once

#include <cstdlib>
#include <cstring>

#include "bridge/master.h"
#include "bridge/protocol.h"

namespace bridge {
namespace text {

struct Entry {
  const char* name;
  uint8_t type;  // msg::kSynthParam, kFxParam, kEngine*
  uint8_t id;    // param id (0 for engine messages)
  uint8_t args;  // values expected
  const char* help;
};

inline const Entry* table(size_t& n) {
  static const Entry kTable[] = {
      {"adsr", msg::kSynthParam, msg::kSynthAdsr, 4, "attack s, decay s, sustain 0..1, release s"},
      {"clearadsr", msg::kSynthParam, msg::kSynthClearAdsr, 0, "back to the voice's envelopes"},
      {"filter", msg::kSynthParam, msg::kSynthFilter, 2, "cutoff Hz (>=19000 off), resonance 0..1"},
      {"brightness", msg::kSynthParam, msg::kSynthBrightness, 1, "0..1, 0.5 = as programmed"},
      {"vibrato", msg::kSynthParam, msg::kSynthVibrato, 2, "rate Hz, depth 0..1"},
      {"tremolo", msg::kSynthParam, msg::kSynthTremolo, 2, "rate Hz, depth 0..1"},
      {"glide", msg::kSynthParam, msg::kSynthGlide, 1, "seconds per octave, 0 = off"},
      {"mono", msg::kSynthParam, msg::kSynthMono, 1, "0 or 1"},
      {"tune", msg::kSynthParam, msg::kSynthTune, 1, "semitones"},
      {"algorithm", msg::kSynthParam, msg::kSynthAlgorithm, 1, "1..32, -1 = the voice's own"},
      {"feedback", msg::kSynthParam, msg::kSynthFeedback, 1, "0..7, -1 = the voice's own"},
      {"arp", msg::kSynthParam, msg::kSynthArp, 4,
       "mode (-1 off, 0 up, 1 down, 2 up-down, 3 random, 4 as played), step in 16ths, octaves 1..4, gate 0.05..1"},
      {"arplatch", msg::kSynthParam, msg::kSynthArpLatch, 1, "0 or 1"},
      {"chorus", msg::kFxParam, msg::kFxChorus, 2, "rate Hz, depth 0..1"},
      {"delay", msg::kFxParam, msg::kFxDelay, 3, "seconds <=1.5, feedback 0..0.95, level 0..1"},
      {"delaysync", msg::kFxParam, msg::kFxDelaySync, 4, "left 16ths, right 16ths, feedback, level"},
      {"tempo", msg::kFxParam, msg::kFxTempo, 1, "bpm 20..400"},
      {"reverb", msg::kFxParam, msg::kFxReverb, 2, "size 0..1, level 0..1"},
      {"source", msg::kEngineSource, 0, 1, "silence|tone|synth|stream (or 0..3)"},
      {"gain", msg::kEngineGain, 0, 1, "0..1"},
      {"tone", msg::kEngineTone, 0, 2, "Hz, amplitude 0..1"},
  };
  n = sizeof(kTable) / sizeof(kTable[0]);
  return kTable;
}

inline const Entry* find(const char* name) {
  size_t n;
  const Entry* t = table(n);
  for (size_t i = 0; i < n; ++i)
    if (std::strcmp(t[i].name, name) == 0) return &t[i];
  return nullptr;
}

// Parses name + comma-separated values ("1200,0.3"). On error returns false
// and points err at a short reason.
inline bool parse(const char* name, const char* values, Master::Setting& out, const char*& err) {
  const Entry* e = name ? find(name) : nullptr;
  if (!e) {
    err = "unknown setting";
    return false;
  }
  out = Master::Setting();
  out.type = e->type;
  out.p.id = e->id;
  const char* s = values ? values : "";

  if (e->type == msg::kEngineSource) {  // words or wire values
    static const char* kNames[] = {"silence", "tone", "synth", "stream"};
    for (int i = 0; i < 4; ++i)
      if (std::strcmp(s, kNames[i]) == 0) {
        out.p.v[0] = float(i);
        return true;
      }
  }

  int n = 0;
  while (*s && n < 4) {
    char* end = nullptr;
    const float v = std::strtof(s, &end);
    if (end == s) {
      err = "not a number";
      return false;
    }
    out.p.v[n++] = v;
    s = end;
    if (*s == ',') ++s;
    else if (*s) {
      err = "values are comma-separated numbers";
      return false;
    }
  }
  if (*s) {
    err = "too many values";
    return false;
  }
  if (n != e->args) {
    err = "wrong number of values";
    return false;
  }
  if (e->type == msg::kEngineSource && (out.p.v[0] < 0 || out.p.v[0] > 3 || out.p.v[0] != float(int(out.p.v[0])))) {
    err = "source is silence|tone|synth|stream";
    return false;
  }
  return true;
}

}  // namespace text
}  // namespace bridge
