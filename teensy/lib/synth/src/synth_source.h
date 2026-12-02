// SynthSource: the FM synth as the engine's Source::Synth (a BlockRenderer).
//
// Owns the synth and two queues: MIDI events, and sound settings. Both are
// filled from the main loop and applied by render() in the audio context at
// the start of the next block (settings first). The synth is mono; the
// effects (chorus, delay, reverb, from lib/fx) run after it in stereo.
//
// The sound settings mirror FmSynth's (see fm_synth.h for units), but are
// safe to call from the main loop:
//   synth.setAdsr(0.01f, 0.3f, 0.6f, 0.8f);
//   synth.setFilter(1200.0f, 0.3f);
//   synth.setReverb(0.7f, 0.3f);
//
// MIDI CCs, besides the synth's own (see FmSynth::controlChange):
//   91 reverb level, 93 chorus depth, 94 delay level.
//
// Arpeggiator (lib/midi/arpeggiator.h): while on, note-ons and note-offs go
// to it instead of the synth, and it plays the pattern at the tempo the
// delay sync uses (setTempo).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "arpeggiator.h"
#include "engine.h"
#include "effects.h"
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
    enum class Kind : uint8_t {
      Adsr, ClearAdsr, Filter, Brightness, Vibrato, Tremolo, Glide, Mono, Tune,
      Algorithm, Feedback, Chorus, Delay, DelaySync, Tempo, Reverb, Arp, ArpLatch
    };
    Kind kind;
    float v[4];
  };
  using SettingQueue = midi::EventQueue<32, Setting>;

  // Allocates the effect buffers (about 380 KB, on the heap): construct at
  // startup, not in the audio context.
  static constexpr float kMaxDelaySeconds = 1.5f;
  explicit SynthSource(uint32_t sampleRate = Engine::kSampleRate)
      : sampleRate_(sampleRate), synth_(sampleRate), chorus_(sampleRate), delay_(sampleRate, kMaxDelaySeconds), reverb_(sampleRate) {}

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
  bool setAlgorithm(int algorithm) { return set(Setting::Kind::Algorithm, static_cast<float>(algorithm)); }
  bool setFeedback(int amount) { return set(Setting::Kind::Feedback, static_cast<float>(amount)); }

  // Effects, in this order after the synth. Each is off at level 0.
  //   chorus: rate Hz, depth 0..1 (stereo widening)
  //   delay:  seconds (up to 1.5), feedback 0..0.95, echo level 0..1
  //           or, like Ableton's Simple Delay, a time per side in 16th
  //           notes at the tempo: setDelaySync(3, 4, 0.4f, 0.3f) is a
  //           dotted eighth left, a quarter right. Longer than 1.5 s clamps.
  //   reverb: size 0..1 (decay), reverb level 0..1
  bool setChorus(float rateHz, float depth) { return set(Setting::Kind::Chorus, rateHz, depth); }
  bool setDelay(float seconds, float feedback, float level) {
    return set(Setting::Kind::Delay, seconds, feedback, level);
  }
  bool setDelaySync(float leftSixteenths, float rightSixteenths, float feedback, float level) {
    return set(Setting::Kind::DelaySync, leftSixteenths, rightSixteenths, feedback, level);
  }
  bool setTempo(float bpm) { return set(Setting::Kind::Tempo, bpm); }
  bool setReverb(float size, float level) { return set(Setting::Kind::Reverb, size, level); }

  // Arpeggiator. on: false plays notes as they come. step: one step in 16th
  // notes (0.5 = 32nds, 2 = 8ths, 4/3 = 8th triplets), at setTempo's bpm.
  // octaves 1..4; gate 0.05..1 of the step. Turning it on or off releases
  // whatever is sounding, so press keys again after switching.
  bool setArp(bool on, Arpeggiator::Mode mode = Arpeggiator::Mode::Up, float step = 1.0f, int octaves = 1,
              float gate = 0.5f) {
    return set(Setting::Kind::Arp, on ? static_cast<float>(mode) : -1.0f, step, static_cast<float>(octaves), gate);
  }
  // Latch: released notes keep arpeggiating until a new chord starts.
  bool setArpLatch(bool on) { return set(Setting::Kind::ArpLatch, on ? 1.0f : 0.0f); }

  // Loads a DX7 voice, main loop side: a 155-byte VCED, or a 128-byte packed
  // bulk-dump entry. Applied at the start of the next block (playing notes
  // are cut, as FmSynth::loadVoice does). One voice in flight: false if the
  // previous one hasn't been picked up yet.
  bool postVoice(const uint8_t* data, bool packed);

  // False if an effect couldn't allocate its buffers at construction. The
  // synth still plays; that effect stays off. Report it at startup.
  bool effectsOk() const { return chorus_.ok() && delay_.ok() && reverb_.ok(); }

  // Listen on one channel (0..15), or kOmni for all.
  void setChannel(uint8_t ch) { channel_ = ch; }

  // Audio context (the I2S interrupt on the Teensy). Fills kBlock frames.
  // No allocation, no blocking.
  void render(int16_t* left, int16_t* right) override;

  // While another source plays: settings and a posted voice still apply, so
  // the queues never back up. Note-ons are dropped (nobody would hear them);
  // note-offs and controllers apply, so nothing is left hanging for later.
  // The effects don't run while idle. Their delay and reverb lines are
  // cleared when the synth is selected again, so an old tail never plays
  // out on switch-back (the same rule as an effect turned back on).
  void idle() override;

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
  void syncDelay();  // sixteenths at the tempo -> delay times
  void applyVoice();

  uint32_t sampleRate_;
  FmSynth synth_;
  fx::Chorus chorus_;
  fx::Delay delay_;
  fx::Reverb reverb_;
  Arpeggiator arp_;
  bool arpOn_ = false;
  bool idled_ = false;  // idle() ran since the last render()
  uint8_t voice_[155];
  bool voicePacked_ = false;
  std::atomic<bool> voicePending_{false};  // main loop fills, audio clears
  float bpm_ = 120.0f;
  float sixteenths_[2] = {0.0f, 0.0f};  // 0: delay set in seconds
  Queue queue_;
  SettingQueue settings_;
  uint8_t channel_ = kOmni;
};
