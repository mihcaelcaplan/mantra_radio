// SynthSource: the FM synth as the engine's Source::Synth (a BlockRenderer).
//
// Owns the synth and two queues: MIDI events, and sound settings. Both are
// filled from the main loop and applied by render() in the audio context at
// the start of the next block (settings first). Mono synth, copied to both
// channels.
//
// The sound settings mirror FmSynth's (see fm_synth.h for units), but are
// safe to call from the main loop:
//   synth.setAdsr(0.01f, 0.3f, 0.6f, 0.8f);
//   synth.setFilter(1200.0f, 0.3f);
#pragma once

#include <cstddef>
#include <cstdint>

#include "engine.h"
#include "event_queue.h"
#include "fm_synth.h"
#include "midi_event.h"

class SynthSource : public BlockRenderer {
 public:
  static constexpr size_t kBlock = Engine::kBlock;
  static constexpr uint8_t kOmni = 0xFF;
  using Queue = midi::EventQueue<256>;

  // A setting change on its way to the audio context.
  struct Setting {
    enum class Kind : uint8_t { Adsr, ClearAdsr, Filter, Brightness, Vibrato, Tremolo, Glide, Mono, Tune };
    Kind kind;
    float v[4];
  };
  using SettingQueue = midi::EventQueue<32, Setting>;

  explicit SynthSource(uint32_t sampleRate = Engine::kSampleRate) : synth_(sampleRate) {}

  // Producer side (main loop). False if the queue is full.
  bool post(const midi::Event& e) { return queue_.push(e); }

  // Sound settings, main loop side. False if the queue is full.
  bool setAdsr(float attack, float decay, float sustain, float release) {
    return set(Setting::Kind::Adsr, attack, decay, sustain, release);
  }
  bool clearAdsr() { return set(Setting::Kind::ClearAdsr); }
  bool setFilter(float cutoffHz, float resonance = 0.0f) {
    return set(Setting::Kind::Filter, cutoffHz, resonance);
  }
  bool setBrightness(float amount) { return set(Setting::Kind::Brightness, amount); }
  bool setVibrato(float rateHz, float depth) { return set(Setting::Kind::Vibrato, rateHz, depth); }
  bool setTremolo(float rateHz, float depth) { return set(Setting::Kind::Tremolo, rateHz, depth); }
  bool setGlide(float secondsPerOctave) { return set(Setting::Kind::Glide, secondsPerOctave); }
  bool setMono(bool on) { return set(Setting::Kind::Mono, on ? 1.0f : 0.0f); }
  bool setTune(float semitones) { return set(Setting::Kind::Tune, semitones); }

  // Listen on one channel (0..15), or kOmni for all.
  void setChannel(uint8_t ch) { channel_ = ch; }

  // Audio context (the I2S interrupt on the Teensy). Fills kBlock frames.
  // No allocation, no blocking.
  void render(int16_t* left, int16_t* right) override;

  // Direct access, audio context only (e.g. loading voices at startup).
  FmSynth& synth() { return synth_; }
  const Queue& queue() const { return queue_; }
  const SettingQueue& settings() const { return settings_; }

 private:
  bool set(Setting::Kind k, float a = 0, float b = 0, float c = 0, float d = 0) {
    return settings_.push(Setting{k, {a, b, c, d}});
  }
  void apply(const midi::Event& e);
  void apply(const Setting& s);

  FmSynth synth_;
  Queue queue_;
  SettingQueue settings_;
  uint8_t channel_ = kOmni;
};
