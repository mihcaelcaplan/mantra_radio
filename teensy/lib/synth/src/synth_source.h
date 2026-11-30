// SynthSource: the FM synth as the engine's Source::Synth (a BlockRenderer).
//
// Owns the synth and the MIDI event queue. Producers push midi::Events from
// the main loop; render() runs in the audio context, applies queued events,
// then renders one block. Mono synth, copied to both channels.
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

  explicit SynthSource(uint32_t sampleRate = Engine::kSampleRate) : synth_(sampleRate) {}

  // Producer side (main loop). False if the queue is full.
  bool post(const midi::Event& e) { return queue_.push(e); }

  // Listen on one channel (0..15), or kOmni for all.
  void setChannel(uint8_t ch) { channel_ = ch; }

  // Audio context (the I2S interrupt on the Teensy). Fills kBlock frames.
  // No allocation, no blocking.
  void render(int16_t* left, int16_t* right) override;

  // Direct access, audio context only (e.g. loading voices at startup).
  FmSynth& synth() { return synth_; }
  const Queue& queue() const { return queue_; }

 private:
  void apply(const midi::Event& e);

  FmSynth synth_;
  Queue queue_;
  uint8_t channel_ = kOmni;
};
