// mantra radio: slim replacement for MicroDexed's config.h.
// Only the settings the FM core needs. No Arduino, no Teensy Audio library,
// so the core builds on the Teensy and on a host machine alike.
#pragma once

#include <stdint.h>

#ifndef AUDIO_BLOCK_SAMPLES
#define AUDIO_BLOCK_SAMPLES 128  // frames per render() call; must be a multiple of 64
#endif

#ifndef MAX_NOTES
#define MAX_NOTES 16  // polyphony. MicroDexed uses 32 on a Teensy 4; lower leaves CPU headroom
#endif

#define DEXED_ENGINE DEXED_ENGINE_MODERN  // or DEXED_ENGINE_MARKI / DEXED_ENGINE_OPL
#define USE_FX 1                          // PluginFx: filter, resonance and output gain

#define TRANSPOSE_FIX 24
#define VOICE_SILENCE_LEVEL 4000

#define MIDI_CONTROLLER_MODE_MAX 2

#define PB_RANGE_MIN 0
#define PB_RANGE_MAX 12
#define PB_STEP_MIN 0
#define PB_STEP_MAX 12
#define MW_RANGE_MIN 0
#define MW_RANGE_MAX 99
#define MW_ASSIGN_MIN 0
#define MW_ASSIGN_MAX 7
#define MW_MODE_MIN 0
#define MW_MODE_MAX MIDI_CONTROLLER_MODE_MAX
#define FC_RANGE_MIN 0
#define FC_RANGE_MAX 99
#define FC_ASSIGN_MIN 0
#define FC_ASSIGN_MAX 7
#define FC_MODE_MIN 0
#define FC_MODE_MAX MIDI_CONTROLLER_MODE_MAX
#define BC_RANGE_MIN 0
#define BC_RANGE_MAX 99
#define BC_ASSIGN_MIN 0
#define BC_ASSIGN_MAX 7
#define BC_MODE_MIN 0
#define BC_MODE_MAX MIDI_CONTROLLER_MODE_MAX
#define AT_RANGE_MIN 0
#define AT_RANGE_MAX 99
#define AT_ASSIGN_MIN 0
#define AT_ASSIGN_MAX 7
#define AT_MODE_MIN 0
#define AT_MODE_MAX MIDI_CONTROLLER_MODE_MAX
#define PORTAMENTO_MODE_MAX 1
#define PORTAMENTO_GLISSANDO_MAX 1
#define PORTAMENTO_TIME_MAX 99

// Portable stand-in for the Teensy Audio library's ARM SSAT helper:
// shift right, then saturate to a signed `bits`-wide value.
static inline int32_t signed_saturate_rshift(int32_t val, int bits, int rshift) {
#if defined(__ARM_ARCH_7EM__)
  int32_t out;
  asm volatile("ssat %0, %1, %2, asr %3" : "=r"(out) : "I"(bits), "r"(val), "I"(rshift));
  return out;
#else
  int32_t out = val >> rshift;
  const int32_t max = (int32_t(1) << (bits - 1));
  if (out > max - 1) return max - 1;
  if (out < -max) return -max;
  return out;
#endif
}

#ifndef constrain
#define constrain(amt, low, high) ((amt) < (low) ? (low) : ((amt) > (high) ? (high) : (amt)))
#endif
