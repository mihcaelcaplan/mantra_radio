#include "effects.h"

#include <cmath>
#include <cstring>
#include <new>

namespace fx {
namespace {

constexpr float kTwoPi = 6.28318530718f;

float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

// Linear interpolation between two neighbours, a samples back from w.
template <typename T>
float readBack(const T* buf, size_t len, size_t w, float a, float scale) {
  float pos = static_cast<float>(w) - a;
  while (pos < 0.0f) pos += static_cast<float>(len);
  size_t i0 = static_cast<size_t>(pos);
  float frac = pos - static_cast<float>(i0);
  if (i0 >= len) i0 -= len;
  size_t i1 = i0 + 1 == len ? 0 : i0 + 1;
  return (buf[i0] + (buf[i1] - buf[i0]) * frac) * scale;
}

int16_t toQ15(float v) {
  v *= 32767.0f;
  if (v > 32767.0f) return 32767;
  if (v < -32768.0f) return -32768;
  return static_cast<int16_t>(std::lrintf(v));
}

// Keeps feedback paths out of denormals, which are slow on most FPUs.
float flush(float v) { return std::fabs(v) < 1e-15f ? 0.0f : v; }

}  // namespace

// ---- Chorus

namespace {
constexpr float kChorusBaseMs = 12.0f;  // centre delay
constexpr float kChorusWidthMs = 6.0f;  // swing at depth 1: 6..18 ms
}  // namespace

Chorus::Chorus(float sampleRate) : sr_(sampleRate) {
  buf_[0] = new (std::nothrow) float[kLen]();
  buf_[1] = new (std::nothrow) float[kLen]();
}

Chorus::~Chorus() {
  delete[] buf_[0];
  delete[] buf_[1];
}

void Chorus::set(float rateHz, float depth) {
  rateHz_ = clampf(rateHz, 0.01f, 10.0f);
  depth_ = clampf(depth, 0.0f, 1.0f);
  wet_.set(depth_ > 0.0f ? 1.0f : 0.0f);
  if (depth_ > 0.0f) width_.set(depth_ * kChorusWidthMs * 0.001f * sr_);
}

void Chorus::reset() {
  if (!ok()) return;
  std::memset(buf_[0], 0, kLen * sizeof(float));
  std::memset(buf_[1], 0, kLen * sizeof(float));
}

void Chorus::process(float* l, float* r, size_t n) {
  if (!active()) return;
  if (wet_.starting()) {
    // Turning on: start from silence, not from what was left in the lines.
    std::memset(buf_[0], 0, kLen * sizeof(float));
    std::memset(buf_[1], 0, kLen * sizeof(float));
  }
  const float base = kChorusBaseMs * 0.001f * sr_;
  const float inc = rateHz_ / sr_;
  float* io[2] = {l, r};
  for (size_t i = 0; i < n; ++i) {
    const float wet = wet_.at(i, n) * 0.5f;
    const float width = width_.at(i, n);
    for (int c = 0; c < 2; ++c) {
      const float lfo = std::sin(kTwoPi * (phase_ + 0.25f * c));
      const float in = io[c][i];
      buf_[c][w_] = in;
      const float d = readBack(buf_[c], kLen, w_, base + width * lfo, 1.0f);
      io[c][i] = in * (1.0f - wet) + d * wet;
    }
    w_ = (w_ + 1) & (kLen - 1);
    phase_ += inc;
    if (phase_ >= 1.0f) phase_ -= 1.0f;
  }
  wet_.done();
  width_.done();
}

// ---- Delay

Delay::Delay(float sampleRate, float maxSeconds) : sr_(sampleRate) {
  len_ = static_cast<size_t>(maxSeconds * sampleRate) + 2;
  buf_[0] = new (std::nothrow) int16_t[len_]();
  buf_[1] = new (std::nothrow) int16_t[len_]();
}

Delay::~Delay() {
  delete[] buf_[0];
  delete[] buf_[1];
}

void Delay::set(float leftSeconds, float rightSeconds, float feedback, float mix) {
  seconds_[0] = clampf(leftSeconds, 0.001f, maxSeconds());
  seconds_[1] = clampf(rightSeconds, 0.001f, maxSeconds());
  feedback_ = clampf(feedback, 0.0f, 0.95f);
  mix_.set(clampf(mix, 0.0f, 1.0f));
}

void Delay::process(float* l, float* r, size_t n) {
  if (!ok()) return;
  if (mix_.silent()) {
    time_[0] = -1.0f;  // off: next time on, start clean at the set times
    return;
  }
  if (time_[0] < 0.0f) {
    std::memset(buf_[0], 0, len_ * sizeof(int16_t));
    std::memset(buf_[1], 0, len_ * sizeof(int16_t));
    time_[0] = seconds_[0] * sr_;
    time_[1] = seconds_[1] * sr_;
  }
  // Time changes glide (about 50 ms), like a tape echo, instead of jumping.
  const float glide = 1.0f - std::exp(-1.0f / (0.05f * sr_));
  const float target[2] = {seconds_[0] * sr_, seconds_[1] * sr_};
  float* io[2] = {l, r};
  for (size_t i = 0; i < n; ++i) {
    const float mix = mix_.at(i, n);
    for (int c = 0; c < 2; ++c) {
      time_[c] += (target[c] - time_[c]) * glide;
      const float in = io[c][i];
      const float echo = readBack(buf_[c], len_, w_, time_[c], 1.0f / 32767.0f);
      buf_[c][w_] = toQ15(in + echo * feedback_);
      io[c][i] = in + echo * mix;
    }
    if (++w_ == len_) w_ = 0;
  }
  mix_.done();
}

// ---- Reverb

namespace {
// Freeverb's tunings (samples at 44.1 kHz); the right side is 23 longer.
constexpr size_t kCombLen[8] = {1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617};
constexpr size_t kAllpassLen[4] = {556, 441, 341, 225};
constexpr size_t kSpread = 23;
constexpr float kInputGain = 0.015f;
constexpr float kWetScale = 3.0f;
constexpr float kDamp = 0.2f;  // high-frequency loss per pass in the combs
}  // namespace

Reverb::Reverb(float sampleRate) {
  feedback_.set(0.7f + 0.28f * size_);
  feedback_.done();
  const float k = sampleRate / 44100.0f;
  size_t total = 0;
  for (int c = 0; c < 2; ++c) {
    for (size_t len : kCombLen) total += static_cast<size_t>((len + c * kSpread) * k);
    for (size_t len : kAllpassLen) total += static_cast<size_t>((len + c * kSpread) * k);
  }
  mem_ = new (std::nothrow) float[total]();
  if (!mem_) return;
  float* p = mem_;
  for (int c = 0; c < 2; ++c) {
    for (int i = 0; i < kCombs; ++i) {
      size_t len = static_cast<size_t>((kCombLen[i] + c * kSpread) * k);
      comb_[c][i] = {p, len, 0, 0.0f};
      p += len;
    }
    for (int i = 0; i < kAllpasses; ++i) {
      size_t len = static_cast<size_t>((kAllpassLen[i] + c * kSpread) * k);
      allpass_[c][i] = {p, len, 0, 0.0f};
      p += len;
    }
  }
}

Reverb::~Reverb() { delete[] mem_; }

void Reverb::set(float size, float mix) {
  size_ = clampf(size, 0.0f, 1.0f);
  feedback_.set(0.7f + 0.28f * size_);  // Freeverb's room-size scale
  mix_.set(clampf(mix, 0.0f, 1.0f));
}

void Reverb::clear() {
  for (int c = 0; c < 2; ++c) {
    for (Line& line : comb_[c]) std::memset(line.buf, 0, line.len * sizeof(float)), line.store = 0;
    for (Line& line : allpass_[c]) std::memset(line.buf, 0, line.len * sizeof(float));
  }
}

float Reverb::tick(float in, float feedback, Line* combs, Line* allpasses) {
  float out = 0.0f;
  for (int i = 0; i < kCombs; ++i) {
    Line& c = combs[i];
    float y = c.buf[c.i];
    c.store = flush(y * (1.0f - kDamp) + c.store * kDamp);
    c.buf[c.i] = in + c.store * feedback;
    if (++c.i == c.len) c.i = 0;
    out += y;
  }
  for (int i = 0; i < kAllpasses; ++i) {
    Line& a = allpasses[i];
    float b = a.buf[a.i];
    a.buf[a.i] = flush(out + b * 0.5f);
    if (++a.i == a.len) a.i = 0;
    out = b - out;
  }
  return out;
}

void Reverb::process(float* l, float* r, size_t n) {
  if (!active()) return;
  if (mix_.starting()) {
    clear();  // turning on: no stale tail
    feedback_.done();  // and no ramp up from a stale feedback
  }
  for (size_t i = 0; i < n; ++i) {
    const float in = (l[i] + r[i]) * kInputGain;
    const float fb = feedback_.at(i, n);
    const float wl = tick(in, fb, comb_[0], allpass_[0]);
    const float wr = tick(in, fb, comb_[1], allpass_[1]);
    const float mix = mix_.at(i, n) * kWetScale;
    l[i] += wl * mix;
    r[i] += wr * mix;
  }
  feedback_.done();
  mix_.done();
}

}  // namespace fx
