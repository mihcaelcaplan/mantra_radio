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
  static constexpr size_t kSlack = 1024;          // ~23 ms band before correcting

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

  // Empties the fifo and goes back to buffering, for a track skip or pause.
  // Safe from the producer side: the audio context does it at the start of
  // the next render() (only the consumer may move the fifo's tail).
  void flush() { flush_.store(true, std::memory_order_release); }

  // Fills kBlock frames. Safe to call from an interrupt.
  void render(int16_t* left, int16_t* right);

  bool buffering() const { return buffering_; }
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
  bool buffering_ = true;
  Stats stats_;
};
