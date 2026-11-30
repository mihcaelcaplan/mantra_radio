// Unit tests for lib/engine. Run: make -C teensy/host test
#include <cassert>
#include <cstdio>
#include <vector>

#include "engine.h"

namespace {

int16_t L[Engine::kBlock], R[Engine::kBlock];

// Push n frames whose left channel counts up from `start`.
void pushRamp(Engine& e, size_t n, int16_t start = 0) {
  std::vector<Frame> v(n);
  for (size_t i = 0; i < n; ++i) v[i] = {int16_t(start + i), int16_t(-(start + i))};
  assert(e.fifo().push(v.data(), n) == n);
}

bool silent() {
  for (size_t i = 0; i < Engine::kBlock; ++i)
    if (L[i] || R[i]) return false;
  return true;
}

void testFifoWraps() {
  FrameFifo<8> f;
  Frame in[6], out[6];
  for (int round = 0; round < 5; ++round) {
    for (int i = 0; i < 6; ++i) in[i] = {int16_t(round * 10 + i), 0};
    assert(f.push(in, 6) == 6);
    assert(f.push(in, 6) == 2);  // only 2 slots left
    assert(f.pop(out, 6) == 6);
    for (int i = 0; i < 6; ++i) assert(out[i].l == round * 10 + i);
    assert(f.skip(10) == 2);
    assert(f.size() == 0);
  }
}

void testToneAndGain() {
  static Engine e;
  e.setSource(Engine::Source::Tone);
  e.setToneAmplitude(1.0f);
  e.render(L, R);
  int peak = 0;
  for (int i = 0; i < 128; ++i) peak = std::max(peak, std::abs(int(L[i])));
  assert(peak > 30000);
  e.setGain(0.5f);
  e.render(L, R);
  peak = 0;
  for (int i = 0; i < 128; ++i) peak = std::max(peak, std::abs(int(L[i])));
  assert(peak > 15000 && peak <= 16384);
}

void testStreamBuffersThenPlays() {
  static Engine e;
  e.setSource(Engine::Source::Stream);
  pushRamp(e, Engine::kTargetFill - 1);
  e.render(L, R);
  assert(silent() && e.buffering());
  pushRamp(e, 1, int16_t(Engine::kTargetFill - 1));
  e.render(L, R);
  assert(!e.buffering());
  for (int i = 0; i < 128; ++i) assert(L[i] == i && R[i] == -i);
  assert(e.stats().dropped == 0 && e.stats().repeated == 0);
}

void testDropWhenFull() {
  static Engine e;
  e.setSource(Engine::Source::Stream);
  pushRamp(e, Engine::kTargetFill + Engine::kSlack + 100);
  e.render(L, R);
  assert(e.stats().dropped == 1);
  assert(L[0] == 1);  // frame 0 skipped
}

void testRepeatWhenLow() {
  static Engine e;
  e.setSource(Engine::Source::Stream);
  pushRamp(e, Engine::kTargetFill);
  e.render(L, R);  // starts playing at target
  e.fifo().skip(e.fifo().size() - (Engine::kTargetFill - Engine::kSlack - 10));
  size_t before = e.fifo().size();
  e.render(L, R);
  assert(e.stats().repeated == 1);
  assert(before - e.fifo().size() == Engine::kBlock - 1);
  assert(L[127] == L[126]);
}

void testUnderrunRebuffers() {
  static Engine e;
  e.setSource(Engine::Source::Stream);
  pushRamp(e, Engine::kTargetFill);
  e.render(L, R);
  e.fifo().skip(e.fifo().size() - 10);
  e.render(L, R);
  assert(silent() && e.buffering() && e.stats().underruns == 1);
}

void testSynthHook() {
  struct Const : BlockRenderer {
    void render(int16_t* l, int16_t* r) override {
      for (size_t i = 0; i < Engine::kBlock; ++i) l[i] = r[i] = 1234;
    }
  } synth;
  static Engine e;
  e.setSource(Engine::Source::Synth);
  e.render(L, R);
  assert(silent());  // no synth attached yet
  e.setSynth(&synth);
  e.render(L, R);
  assert(L[0] == 1234 && R[127] == 1234);
}

}  // namespace

int main() {
  testSynthHook();
  testFifoWraps();
  testToneAndGain();
  testStreamBuffersThenPlays();
  testDropWhenFull();
  testRepeatWhenLow();
  testUnderrunRebuffers();
  std::printf("engine tests passed\n");
  return 0;
}
