// Host tests for lib/fx: chorus, delay, reverb on their own.
#include <cmath>
#include <cstdio>
#include <vector>

#include "effects.h"

// For testAllocationFailure: allocations over 1 GB fail and return null (as
// on the Teensy, which builds without exceptions) instead of aborting.
extern "C" const char* __asan_default_options() {
  return "allocator_may_return_null=1:max_allocation_size_mb=1024";
}

namespace {
int failures = 0;
#define CHECK(cond)                                                        \
  do {                                                                     \
    if (!(cond)) {                                                         \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      failures++;                                                          \
    }                                                                      \
  } while (0)

constexpr size_t kBlock = 128;
constexpr float kSr = 44100.0f;

struct Stereo {
  std::vector<float> l, r;
};

// Runs input (mono, both sides) through process() in blocks.
template <typename F>
Stereo run(const std::vector<float>& in, F process) {
  Stereo out{in, in};
  for (size_t i = 0; i + kBlock <= in.size(); i += kBlock) process(&out.l[i], &out.r[i], kBlock);
  return out;
}

std::vector<float> impulse(float seconds, size_t at) {
  std::vector<float> x(static_cast<size_t>(seconds * kSr) / kBlock * kBlock, 0.0f);
  x[at] = 1.0f;
  return x;
}

std::vector<float> sine(float hz, float seconds) {
  std::vector<float> x(static_cast<size_t>(seconds * kSr) / kBlock * kBlock);
  for (size_t i = 0; i < x.size(); ++i) x[i] = 0.5f * std::sin(6.2831853f * hz * i / kSr);
  return x;
}

size_t argmaxAfter(const std::vector<float>& x, size_t from) {
  size_t best = from;
  for (size_t i = from; i < x.size(); ++i)
    if (std::fabs(x[i]) > std::fabs(x[best])) best = i;
  return best;
}

bool finite(const Stereo& s) {
  for (size_t i = 0; i < s.l.size(); ++i)
    if (!std::isfinite(s.l[i]) || !std::isfinite(s.r[i]) || std::fabs(s.l[i]) > 4 || std::fabs(s.r[i]) > 4)
      return false;
  return true;
}

void testOffIsTransparent() {
  fx::Chorus c;
  fx::Delay d;
  fx::Reverb v;
  auto x = sine(440, 0.5f);
  auto out = run(x, [&](float* l, float* r, size_t n) {
    c.process(l, r, n);
    d.process(l, r, n);
    v.process(l, r, n);
  });
  CHECK(out.l == x && out.r == x);
  CHECK(!c.active() && !d.active() && !v.active());
}

void testDelay() {
  fx::Delay d;
  d.set(0.25f, 0.5f, 1.0f);
  const size_t at = kBlock * 2;  // after the level ramp
  auto out = run(impulse(1.0f, at), [&](float* l, float* r, size_t n) { d.process(l, r, n); });
  const size_t echo1 = argmaxAfter(out.l, at + 1);
  const size_t echo2 = argmaxAfter(out.l, echo1 + 100);
  std::fprintf(stderr, "delay: echoes at %.4f s (%.2f), %.4f s (%.2f)\n", (echo1 - at) / kSr,
               out.l[echo1], (echo2 - at) / kSr, out.l[echo2]);
  CHECK(echo1 - at == 11025);
  CHECK(std::fabs(out.l[echo1] - 1.0f) < 0.01f);
  CHECK(echo2 - at == 22050);
  CHECK(std::fabs(out.l[echo2] - 0.5f) < 0.01f);
  CHECK(out.l == out.r);

  // Off then on again: no echo of what was played before.
  d.set(0.25f, 0.5f, 0.0f);
  run(sine(300, 0.1f), [&](float* l, float* r, size_t n) { d.process(l, r, n); });
  d.set(0.25f, 0.5f, 1.0f);
  auto quiet = run(std::vector<float>(kBlock * 200, 0.0f), [&](float* l, float* r, size_t n) { d.process(l, r, n); });
  CHECK(quiet.l[argmaxAfter(quiet.l, 0)] == 0.0f);

  // Separate times per side (Ableton's Simple Delay layout).
  fx::Delay s;
  s.set(0.1f, 0.15f, 0.0f, 1.0f);
  auto lr = run(impulse(0.5f, at), [&](float* l, float* r, size_t n) { s.process(l, r, n); });
  CHECK(argmaxAfter(lr.l, at + 1) - at == 4410);
  CHECK(argmaxAfter(lr.r, at + 1) - at == 6615);
}

// Seconds until the impulse response stays below -60 dB of its peak.
float decayTime(const Stereo& s) {
  float peak = 0;
  for (float v : s.l) peak = std::fmax(peak, std::fabs(v));
  size_t last = 0;
  for (size_t i = 0; i < s.l.size(); ++i)
    if (std::fabs(s.l[i]) > peak * 0.001f) last = i;
  return last / kSr;
}

void testReverb() {
  fx::Reverb small, big;
  small.set(0.2f, 0.5f);
  big.set(0.9f, 0.5f);
  auto x = impulse(8.0f, kBlock * 2);
  auto a = run(x, [&](float* l, float* r, size_t n) { small.process(l, r, n); });
  auto b = run(x, [&](float* l, float* r, size_t n) { big.process(l, r, n); });
  std::fprintf(stderr, "reverb: -60 dB after %.2f s (size 0.2), %.2f s (size 0.9)\n", decayTime(a),
               decayTime(b));
  CHECK(finite(a) && finite(b));
  CHECK(decayTime(a) > 0.2f);
  CHECK(decayTime(b) > 2.0f * decayTime(a));
  CHECK(a.l != a.r);  // the two sides are decorrelated

  // The tail dies to exact zeros (no denormal crawl).
  auto tail = run(std::vector<float>(static_cast<size_t>(kSr * 20) / kBlock * kBlock, 0.0f),
                  [&](float* l, float* r, size_t n) { small.process(l, r, n); });
  CHECK(tail.l.back() == 0.0f && tail.r.back() == 0.0f);
}

void testChorus() {
  fx::Chorus c;
  c.set(1.0f, 0.7f);
  auto out = run(sine(440, 1.0f), [&](float* l, float* r, size_t n) { c.process(l, r, n); });
  CHECK(finite(out));
  CHECK(out.l != out.r);  // mono in, stereo out
  double diff = 0, sum = 0;
  for (size_t i = 0; i < out.l.size(); ++i) diff += std::fabs(out.l[i] - out.r[i]), sum += std::fabs(out.l[i]);
  std::fprintf(stderr, "chorus: L/R difference %.0f%% of level\n", 100.0 * diff / sum);
  CHECK(diff > 0.05 * sum);
}
void testAllocationFailure() {
  // A delay line over the allocation cap: allocation fails. The
  // effect reports it and passes audio through instead of crashing later.
  fx::Delay d(44100.0f, 1e5f);  // 8.8 GB, over the 1 GB cap above
  CHECK(!d.ok());
  d.set(0.3f, 0.5f, 1.0f);
  CHECK(!d.active());
  auto x = sine(440, 0.1f);
  auto out = run(x, [&](float* l, float* r, size_t n) { d.process(l, r, n); });
  CHECK(out.l == x && out.r == x);
  fx::Delay fine;
  CHECK(fine.ok());
}
}  // namespace

int main() {
  testOffIsTransparent();
  testDelay();
  testReverb();
  testChorus();
  testAllocationFailure();
  if (failures) return 1;
  std::fprintf(stderr, "fx_test: all passed\n");
  return 0;
}
