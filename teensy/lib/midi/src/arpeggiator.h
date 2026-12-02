// Arpeggiator: turns held notes into a stepped pattern, clocked by audio.
//
// Plain C++, no allocation. Lives in the audio context: SynthSource feeds it
// the note-ons and note-offs it receives while the arpeggiator is on, and
// calls advance() once per block, which emits the pattern's notes. Steps
// land on block boundaries (128 frames, ~2.9 ms), like all MIDI into the
// synth; the step clock itself keeps a fractional phase, so the tempo is
// exact over time.
//
//   Arpeggiator arp;
//   arp.configure(Arpeggiator::Mode::Up, 1.0f, 2, 0.5f);  // 16ths, 2 octaves, half gate
//   arp.noteOn(60, 100); arp.noteOn(64, 100); arp.noteOn(67, 100);
//   arp.advance(128, 120.0f, 44100, [](uint8_t note, uint8_t vel) { ... });  // vel 0 = off
//
// Pattern: the held notes, then the same an octave up, for `octaves`
// octaves. Up/Down sort by pitch, Played keeps the order keys went down.
// UpDown doesn't repeat the top and bottom notes. The first key down starts
// the pattern at once; releasing the last key stops it, unless latched. With
// latch, released notes keep playing until a key goes down with none held,
// which starts a new set.
#pragma once

#include <cstddef>
#include <cstdint>

class Arpeggiator {
 public:
  enum class Mode : uint8_t { Up, Down, UpDown, Random, Played };
  static constexpr size_t kMaxNotes = 16;

  // step: length of one step in 16th notes (0.5 = 32nds, 2 = 8ths,
  // 4/3 = 8th triplets). octaves 1..4. gate: the share of the step a note
  // sounds, 0.05..1.
  void configure(Mode mode, float step, int octaves, float gate) {
    mode_ = mode;
    step_ = step < 0.125f ? 0.125f : step > 16.0f ? 16.0f : step;
    octaves_ = octaves < 1 ? 1 : octaves > 4 ? 4 : octaves;
    gate_ = gate < 0.05f ? 0.05f : gate > 1.0f ? 1.0f : gate;
  }
  // Turning latch off releases the notes no key is holding.
  void setLatch(bool on) {
    latch_ = on;
    if (!on) {
      size_t n = 0;
      for (size_t i = 0; i < count_; ++i)
        if (notes_[i].down) notes_[n++] = notes_[i];
      count_ = n;
    }
  }

  void noteOn(uint8_t note, uint8_t velocity) {
    if (velocity == 0) return noteOff(note);
    if (latch_ && !anyDown()) count_ = 0;  // a fresh chord replaces the latched one
    for (size_t i = 0; i < count_; ++i)
      if (notes_[i].note == note) {
        notes_[i].down = true;
        notes_[i].velocity = velocity;
        return;
      }
    if (count_ == kMaxNotes) return;
    if (count_ == 0) start_ = true;
    notes_[count_++] = Held{note, velocity, true};
  }

  void noteOff(uint8_t note) {
    for (size_t i = 0; i < count_; ++i) {
      if (notes_[i].note != note) continue;
      if (latch_) {
        notes_[i].down = false;
      } else {
        for (size_t j = i + 1; j < count_; ++j) notes_[j - 1] = notes_[j];
        --count_;
      }
      return;
    }
  }

  // Forget every note. Emits the note-off for the one sounding.
  template <typename Emit>
  void clear(Emit&& emit) {
    count_ = 0;
    stopSounding(emit);
  }

  // Runs the clock for `frames` frames; emit(note, velocity) for each note
  // on, emit(note, 0) for each note off.
  template <typename Emit>
  void advance(uint32_t frames, float bpm, uint32_t sampleRate, Emit&& emit) {
    if (count_ == 0) {
      stopSounding(emit);
      pos_ = 0;
      return;
    }
    const double stepFrames = step_ * 15.0 / bpm * sampleRate;  // a 16th is 60/bpm/4 s
    if (start_) {
      start_ = false;
      phase_ = stepFrames;  // fire now
      pos_ = 0;
    }
    // Gate end within this block?
    if (sounding_ >= 0 && phase_ >= stepFrames * gate_) stopSounding(emit);
    if (phase_ >= stepFrames) {
      phase_ -= stepFrames;
      if (phase_ >= stepFrames) phase_ = 0;  // tempo jumped: don't burst
      stopSounding(emit);
      uint8_t vel = 0;
      const int note = next(vel);
      if (note >= 0) {
        emit(static_cast<uint8_t>(note), vel);
        sounding_ = note;
      }
    }
    phase_ += frames;
  }

  size_t held() const { return count_; }
  int sounding() const { return sounding_; }

 private:
  struct Held {
    uint8_t note, velocity;
    bool down;  // key still held (latched notes may be up)
  };

  bool anyDown() const {
    for (size_t i = 0; i < count_; ++i)
      if (notes_[i].down) return true;
    return false;
  }

  template <typename Emit>
  void stopSounding(Emit& emit) {
    if (sounding_ >= 0) emit(static_cast<uint8_t>(sounding_), 0);
    sounding_ = -1;
  }

  // The note at the pattern's next position, -1 if it's above MIDI range.
  int next(uint8_t& vel) {
    Held order[kMaxNotes];
    for (size_t i = 0; i < count_; ++i) order[i] = notes_[i];
    if (mode_ != Mode::Played)  // insertion sort by pitch
      for (size_t i = 1; i < count_; ++i)
        for (size_t j = i; j > 0 && order[j - 1].note > order[j].note; --j) {
          Held t = order[j];
          order[j] = order[j - 1];
          order[j - 1] = t;
        }
    const uint32_t len = static_cast<uint32_t>(count_) * octaves_;
    uint32_t idx;
    switch (mode_) {
      case Mode::Down: idx = len - 1 - pos_ % len; break;
      case Mode::UpDown: {
        const uint32_t cycle = len > 1 ? 2 * len - 2 : 1;
        const uint32_t p = pos_ % cycle;
        idx = p < len ? p : cycle - p;
        break;
      }
      case Mode::Random:
        rng_ ^= rng_ << 13, rng_ ^= rng_ >> 17, rng_ ^= rng_ << 5;  // xorshift32
        idx = rng_ % len;
        break;
      default: idx = pos_ % len; break;  // Up, Played
    }
    ++pos_;
    const Held& h = order[idx % count_];
    vel = h.velocity;
    const int note = h.note + 12 * static_cast<int>(idx / count_);
    return note <= 127 ? note : -1;
  }

  Held notes_[kMaxNotes];
  size_t count_ = 0;
  Mode mode_ = Mode::Up;
  float step_ = 1.0f;
  int octaves_ = 1;
  float gate_ = 0.5f;
  bool latch_ = false;
  bool start_ = false;
  double phase_ = 0;
  uint32_t pos_ = 0;
  int sounding_ = -1;
  uint32_t rng_ = 0x9E3779B9u;
};
