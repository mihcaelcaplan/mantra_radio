// Unit tests for lib/engine. Run: make -C teensy/host test
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <memory>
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

// Producer side of a stream, like the ESP32: audio arrives on its own clock
// (ppm off the engine's), smoothly or in bursts like A2DP after radio gaps,
// into a hold buffer that is forwarded as fast as the fifo has room (credit).
struct Producer {
  double ppm = 0;
  size_t burst = 0;  // 0: smooth
  double owed = 0;
  size_t hold = 0;   // frames waiting for fifo room
  void block(Engine& e) {
    static Frame zeros[Engine::kFifoFrames];
    owed += Engine::kBlock * (1.0 + ppm * 1e-6);
    const double unit = burst ? static_cast<double>(burst) : 1.0;
    while (owed >= unit) {
      const size_t n = burst ? burst : static_cast<size_t>(owed);
      hold += n;
      owed -= static_cast<double>(n);
    }
    const size_t room = Engine::kFifoFrames - e.fifo().size();
    const size_t n = hold < room ? hold : room;
    e.fifo().push(zeros, n);
    hold -= n;
  }
};

struct RunResult {
  size_t minFill = SIZE_MAX, maxFill = 0;
};

// Runs a stream for `seconds`.
RunResult run(Engine& e, Producer& p, double seconds) {
  RunResult r;
  const size_t blocks = static_cast<size_t>(seconds * Engine::kSampleRate / Engine::kBlock);
  for (size_t b = 0; b < blocks; ++b) {
    p.block(e);
    const size_t fill = e.fifo().size();
    if (!e.buffering()) r.minFill = std::min(r.minFill, fill), r.maxFill = std::max(r.maxFill, fill);
    e.render(L, R);
  }
  return r;
}

void startStream(Engine& e) {
  e.setSource(Engine::Source::Stream);
  pushRamp(e, Engine::kTargetFill);
  e.render(L, R);
  assert(!e.buffering());
}

void testDropWhenFull() {
  // After the 2 s learning window, the level rises by 2000 and stays:
  // drops, one per kCorrectEvery blocks at most, until back in the band.
  static Engine e;
  startStream(e);
  Producer p;
  run(e, p, 3.0);
  assert(e.stats().dropped == 0 && std::fabs(e.referenceFill() - Engine::kTargetFill) < 200);
  pushRamp(e, 2000);
  run(e, p, 5.0);
  const uint32_t d = e.stats().dropped;
  std::printf("  level +2000 after learning: %u drops\n", d);
  assert(d > 0 && d <= 2000 && e.stats().repeated == 0);
}

void testRepeatWhenLow() {
  static Engine e;
  startStream(e);
  Producer p;
  run(e, p, 3.0);
  e.fifo().skip(2000);
  run(e, p, 5.0);
  const uint32_t rep = e.stats().repeated;
  std::printf("  level -2000 after learning: %u repeats\n", rep);
  assert(rep > 0 && rep <= 2000 && e.stats().dropped == 0 && e.stats().underruns == 0);
}

void testRepeatedFrameIsTheLast() {
  // When a frame is repeated, it is the block's last frame, played twice.
  static Engine e;
  e.setSource(Engine::Source::Stream);
  pushRamp(e, Engine::kTargetFill);
  for (uint32_t i = 0; i < Engine::kLearnBlocks + 1; ++i) {
    pushRamp(e, Engine::kBlock);
    e.render(L, R);
  }
  e.fifo().skip(3000);
  for (uint32_t i = 0; i < 5000 && e.stats().repeated == 0; ++i) {
    pushRamp(e, Engine::kBlock - 1, 0);
    e.render(L, R);
  }
  assert(e.stats().repeated == 1);
  assert(L[127] == L[126]);
}

void testBurstsDontCorrect() {
  // A2DP-like bursts with no clock error: no drift corrections at all.
  // 2646 frames = 60 ms (the burst the ESP32 sim first showed clicks with),
  // up to 7938 = 180 ms, about the largest the ESP32's 8192-frame hold
  // buffer can pass on. Several phases each, via the start offset.
  for (size_t burst : {880u, 2646u, 4096u, 6615u, 7938u})
  for (size_t phase : {0u, 1u, 2u, 3u}) {
    auto owned = std::make_unique<Engine>();  // fresh each case (64 KB fifo: heap)
    Engine& e = *owned;
    startStream(e);
    Producer p;
    p.burst = burst;
    p.owed = static_cast<double>(burst) * phase / 4.0;
    RunResult r = run(e, p, 120.0);
    std::printf("  bursts of %zu (phase %zu/4), 120 s: dropped %u repeated %u underruns %u, fill %zu..%zu, ref %.0f\n",
                burst, phase, e.stats().dropped, e.stats().repeated, e.stats().underruns, r.minFill, r.maxFill,
                e.referenceFill());
    assert(e.stats().dropped == 0 && e.stats().repeated == 0 && e.stats().underruns == 0);
  }
}

void testDriftStaysBounded() {
  // A real clock offset still gets corrected: over 15 minutes the fill
  // stays near the band and never runs dry or overflows. Smooth and bursty.
  struct Case {
    double ppm;
    size_t burst;
  };
  for (Case c : {Case{200, 0}, Case{-200, 0}, Case{200, 2646}, Case{-200, 4096}, Case{200, 7938}, Case{-200, 7938},
                 Case{800, 0}, Case{-800, 2646}}) {
    auto owned = std::make_unique<Engine>();  // fresh each case (64 KB fifo: heap)
    Engine& e = *owned;
    startStream(e);
    Producer p;
    p.ppm = c.ppm;
    p.burst = c.burst;
    RunResult r = run(e, p, 900.0);
    const uint32_t corr = e.stats().dropped + e.stats().repeated;
    // Frames the offset adds or removes in 15 min, minus what the band absorbs.
    const double drift = std::fabs(c.ppm) * 1e-6 * Engine::kSampleRate * 900.0;
    std::printf("  %+.0f ppm, bursts %zu, 900 s: dropped %u repeated %u (drift %.0f frames) underruns %u, "
                "fill %zu..%zu\n",
                c.ppm, c.burst, e.stats().dropped, e.stats().repeated, drift, e.stats().underruns, r.minFill,
                r.maxFill);
    assert(e.stats().underruns == 0);
    assert(r.maxFill < Engine::kFifoFrames);
    assert(corr <= drift);                          // no spurious extra corrections
    assert(corr + Engine::kSlack + 8192 >= drift);  // and it keeps up
    assert(c.ppm > 0 ? e.stats().repeated == 0 : e.stats().dropped == 0);
  }
}

void testPatternChange() {
  // Smooth for 30 s, then 180 ms bursts (the phone wanders off): the level
  // the bursts settle at may differ from the learned one. Report how many
  // corrections that costs.
  for (size_t phase : {0u, 1u, 2u, 3u}) {
    auto owned = std::make_unique<Engine>();
    Engine& e = *owned;
    startStream(e);
    Producer p;
    run(e, p, 30.0);
    p.burst = 7938;
    p.owed = 7938.0 * phase / 4.0;
    run(e, p, 120.0);
    std::printf("  smooth -> 180 ms bursts (phase %zu/4): dropped %u repeated %u underruns %u\n", phase,
                e.stats().dropped, e.stats().repeated, e.stats().underruns);
    assert(e.stats().underruns == 0);
  }
}

void testFlushKeepsLaterAudio() {
  // A track skip: old audio, flush, new audio, all before the next block.
  // Only the old audio goes.
  static Engine e;
  startStream(e);
  e.fifo().skip(e.fifo().size() - 500);  // 500 frames of the old track left
  e.flush();
  pushRamp(e, Engine::kTargetFill, 20000);  // new track: 20000..
  e.render(L, R);
  assert(e.fifo().size() == Engine::kTargetFill - Engine::kBlock);
  assert(L[0] == 20000);  // buffered to the target again, then played the new track

  // A flush while another source plays only covers what was there then.
  static Engine f;
  f.setSource(Engine::Source::Tone);
  pushRamp(f, 300, 1);
  f.flush();
  f.render(L, R);
  assert(f.fifo().size() == 0);
  pushRamp(f, Engine::kTargetFill, 7);  // a later stream
  f.render(L, R);
  f.setSource(Engine::Source::Stream);
  f.render(L, R);
  assert(L[0] == 7);  // its start survives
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
  testRepeatedFrameIsTheLast();
  testBurstsDontCorrect();
  testDriftStaysBounded();
  testUnderrunRebuffers();
  testFlushKeepsLaterAudio();
  testPatternChange();
  std::printf("engine tests passed\n");
  return 0;
}
