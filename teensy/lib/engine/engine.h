// The audio engine. Plain C++: no Arduino, no Audio library, no hardware.
//
// render() is called once per audio block (by the I2S interrupt on the
// Teensy, by the simulated I2S clock on host) and fills 128 stereo frames.
//
// Sources:
//   Tone   - built-in sine, for bring-up.
//   Synth  - any BlockRenderer (the MicroDexed port in lib/synth).
//   Stream - frames pushed into fifo() by the bridge (Bluetooth audio from
//            the ESP32). Buffered ~200 ms; clock drift between the phone and
//            the I2S clock is absorbed by dropping or repeating one frame.
//
// Drift correction reads a smoothed fill level against a learned reference,
// not the raw fill against kTargetFill. Bluetooth audio arrives in bursts
// (up to ~180 ms of audio at once after a radio gap), which swing the raw
// fill by thousands of frames; where that sawtooth sits relative to the
// target depends on the bursts' phase when buffering ended. Correcting on
// it gave spurious drops and repeats: audible clicks. So:
//  - for the first kLearnBlocks (2 s) of playback, no corrections: the mean
//    fill over that window becomes the reference (it equals kTargetFill for
//    smooth arrival, so smooth streams behave as before);
//  - after that, a ~1 s moving average of the fill is compared with the
//    reference, with a +-kSlack band;
//  - at most one frame is corrected every kCorrectEvery blocks;
//  - a low-water guard: if the lowest raw fill of the last second or two
//    dips under kLowWater, repeat (at the same rate) whatever the band
//    says. Large bursts put the sawtooth's trough close to empty; this
//    keeps slow negative drift from walking it into an underrun.
// Real clock drift is tens of ppm, a few frames a second, so slow is fine.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "frame_fifo.h"

// Something that fills one block (Engine::kBlock frames) of stereo audio.
// Called from the audio interrupt: no allocation, no blocking.
struct BlockRenderer {
  virtual ~BlockRenderer() = default;
  virtual void render(int16_t* left, int16_t* right) = 0;
  // Called instead of render() while this renderer isn't the selected
  // source, once per block: a chance to drain queues without making sound.
  virtual void idle() {}
};

class Engine {
 public:
  static constexpr uint32_t kSampleRate = 44100;
  static constexpr size_t kBlock = 128;           // frames per render() call
  static constexpr size_t kFifoFrames = 16384;    // ~371 ms
  static constexpr size_t kTargetFill = 8820;     // 200 ms: start/hold level
  static constexpr size_t kSlack = 1024;           // ~23 ms band around the reference
  static constexpr float kSmoothBlocks = 345.0f;   // fill average time constant: ~1 s
  static constexpr uint32_t kLearnBlocks = 690;    // 2 s to learn the reference
  static constexpr size_t kLowWater = 512;         // ~12 ms: the guard's floor
  static constexpr uint32_t kMinWindow = 345;      // blocks per window of the low-water minimum
  // At most one corrected frame per 8 blocks: 43 frames/s, which follows
  // clock errors up to ~975 ppm (real drift: tens of ppm).
  static constexpr uint32_t kCorrectEvery = 8;

  enum class Source : uint8_t { Silence, Tone, Synth, Stream };

  struct Stats {
    uint32_t blocks = 0;
    uint32_t underruns = 0;  // stream ran dry; went back to buffering
    uint32_t dropped = 0;    // frames skipped to correct a fast producer
    uint32_t repeated = 0;   // frames repeated to correct a slow producer
  };

  using Fifo = FrameFifo<kFifoFrames>;

  void setSource(Source s);
  Source source() const { return source_; }

  // Renderer for Source::Synth. Not owned. Null plays silence.
  void setSynth(BlockRenderer* synth) { synth_ = synth; }

  void setToneFrequency(float hz) { toneHz_ = hz; }
  void setToneAmplitude(float a) { toneAmp_ = a; }

  // Software gain, 0..1. On hardware the codec does volume; this is a
  // master trim (and the whole volume control on host).
  void setGain(float g);
  float gain() const { return gain_; }

  // Bridge pushes here (producer side).
  Fifo& fifo() { return fifo_; }

  // Discards the audio pushed so far and goes back to buffering, for a
  // track skip or pause. Producer side (the bridge). The audio context does
  // the discard at the start of the next render(), whatever the source, and
  // only up to this call: audio pushed after flush() (the new track, often
  // in the same bridge frame) is kept.
  void flush() {
    flushMark_.store(fifo_.mark(), std::memory_order_relaxed);
    flush_.store(true, std::memory_order_release);
  }

  // Fills kBlock frames. Safe to call from an interrupt.
  void render(int16_t* left, int16_t* right);

  bool buffering() const { return buffering_; }
  // The smoothed fill drift correction reads (frames). Audio context.
  float smoothedFill() const { return avgFill_; }
  // The fill drift correction holds to: learned in the first 2 s of play.
  float referenceFill() const { return ref_; }
  const Stats& stats() const { return stats_; }

 private:
  void renderTone(int16_t* l, int16_t* r);
  void renderStream(int16_t* l, int16_t* r);
  void applyGain(int16_t* l, int16_t* r);

  Source source_ = Source::Tone;
  float toneHz_ = 440.0f;
  float toneAmp_ = 0.5f;
  float phase_ = 0.0f;  // 0..1
  float gain_ = 1.0f;
  int32_t gainQ15_ = 32768;

  BlockRenderer* synth_ = nullptr;
  Fifo fifo_;
  std::atomic<bool> flush_{false};
  std::atomic<uint32_t> flushMark_{0};
  bool buffering_ = true;
  float avgFill_ = 0.0f;
  float ref_ = static_cast<float>(kTargetFill);
  double learnSum_ = 0.0;
  uint32_t learned_ = 0;  // blocks of the learning window so far
  uint32_t sinceCorrect_ = 0;
  size_t curMin_ = SIZE_MAX;   // lowest fill in this window
  size_t lastMin_ = SIZE_MAX;  // and in the previous one
  uint32_t minBlocks_ = 0;
  Stats stats_;
};
