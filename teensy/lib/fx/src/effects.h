// Stereo audio effects in plain C++: chorus, delay, reverb.
//
// Each works in place on float blocks (-1..1). Buffers are allocated in the
// constructor; process() never allocates or blocks, so it can run in the
// audio interrupt. Settings can change at any time: levels ramp over one
// block and the delay time glides, so changes don't click.
//
// An effect that is off (its level 0) costs nothing. Its buffers are cleared
// when it is turned back on, so no stale audio comes out.
//
// Allocation uses nothrow new (the Teensy builds without exceptions, where a
// failed new returns null either way). If it fails, ok() is false and the
// effect stays off for good: set() is accepted, process() passes audio
// through. Check ok() at startup and report it.
#pragma once

#include <cstddef>
#include <cstdint>

namespace fx {

// A value that moves to its target linearly over one block.
class Ramp {
 public:
  void set(float target) { target_ = target; }
  float target() const { return target_; }
  float value() const { return value_; }
  bool starting() const { return value_ == 0.0f && target_ > 0.0f; }
  bool silent() const { return value_ == 0.0f && target_ == 0.0f; }
  // Value for sample i of n; call done() after the block.
  float at(size_t i, size_t n) const { return value_ + (target_ - value_) * (i + 1) / n; }
  void done() { value_ = target_; }

 private:
  float value_ = 0.0f;
  float target_ = 0.0f;
};

// Two modulated delay lines, one per side, their LFOs a quarter cycle apart:
// widens a mono source into stereo. depth 0..1 (0 = off), rate in Hz.
class Chorus {
 public:
  explicit Chorus(float sampleRate = 44100.0f);
  ~Chorus();
  Chorus(const Chorus&) = delete;
  Chorus& operator=(const Chorus&) = delete;

  void set(float rateHz, float depth);
  void reset();  // forget the lines' contents (audio context)
  float rate() const { return rateHz_; }
  float depth() const { return depth_; }
  bool ok() const { return buf_[0] && buf_[1]; }
  bool active() const { return ok() && !wet_.silent(); }
  void process(float* l, float* r, size_t n);

 private:
  static constexpr size_t kLen = 2048;  // 46 ms at 44.1 kHz; power of two
  float sr_;
  float* buf_[2] = {nullptr, nullptr};
  size_t w_ = 0;
  float phase_ = 0.0f;  // 0..1
  float rateHz_ = 0.8f;
  float depth_ = 0.0f;
  Ramp wet_;
  Ramp width_;  // modulation width in samples
};

// Echo with feedback, laid out like Ableton's Simple Delay: a time per side,
// one feedback, one level. Times up to the maximum given to the constructor;
// feedback 0..0.95; mix = echo level 0..1 (0 = off; the dry signal always
// passes at full level). Changing a time glides the echo there, which
// bends its pitch (Ableton's "Repitch" mode).
class Delay {
 public:
  explicit Delay(float sampleRate = 44100.0f, float maxSeconds = 1.0f);
  ~Delay();
  Delay(const Delay&) = delete;
  Delay& operator=(const Delay&) = delete;

  void set(float seconds, float feedback, float mix) { set(seconds, seconds, feedback, mix); }
  void set(float leftSeconds, float rightSeconds, float feedback, float mix);
  void reset() { time_[0] = -1.0f; }  // lines cleared at the next process()
  float seconds(int side = 0) const { return seconds_[side]; }
  float maxSeconds() const { return (len_ - 2) / sr_; }
  float feedback() const { return feedback_; }
  float mix() const { return mix_.target(); }
  bool ok() const { return buf_[0] && buf_[1]; }
  bool active() const { return ok() && !mix_.silent(); }
  void process(float* l, float* r, size_t n);

 private:
  float sr_;
  size_t len_ = 0;
  int16_t* buf_[2] = {nullptr, nullptr};  // int16 keeps a second of stereo at 176 KB
  size_t w_ = 0;
  float seconds_[2] = {0.3f, 0.3f};
  float feedback_ = 0.3f;
  float time_[2] = {-1.0f, -1.0f};  // current delay in samples; glides to seconds_
  Ramp mix_;
};

// Room reverb: Schroeder/Moorer design as in Freeverb (8 damped combs into
// 4 allpasses, per side). size 0..1 sets the decay; mix = reverb level 0..1
// (0 = off; the dry signal always passes at full level).
class Reverb {
 public:
  explicit Reverb(float sampleRate = 44100.0f);
  ~Reverb();
  Reverb(const Reverb&) = delete;
  Reverb& operator=(const Reverb&) = delete;

  void set(float size, float mix);
  void reset() {
    if (ok()) clear();
  }
  float size() const { return size_; }
  float mix() const { return mix_.target(); }
  bool ok() const { return mem_ != nullptr; }
  bool active() const { return ok() && !mix_.silent(); }
  void process(float* l, float* r, size_t n);

 private:
  static constexpr int kCombs = 8;
  static constexpr int kAllpasses = 4;
  struct Line {
    float* buf;
    size_t len;
    size_t i;
    float store;  // comb damping filter state
  };
  float tick(float in, float feedback, Line* combs, Line* allpasses);
  void clear();

  float* mem_ = nullptr;
  Line comb_[2][kCombs];
  Line allpass_[2][kAllpasses];
  float size_ = 0.5f;
  Ramp feedback_;  // ramps too: a size change while ringing doesn't step
  Ramp mix_;
};

}  // namespace fx
