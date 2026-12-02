// Host test for the arpeggiator (lib/midi/arpeggiator.h) on its own, and
// through SynthSource and the engine.
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "arpeggiator.h"
#include "engine.h"
#include "synth_source.h"

namespace {
int failures = 0;
#define CHECK(cond)                                                        \
  do {                                                                     \
    if (!(cond)) {                                                         \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      failures++;                                                          \
    }                                                                      \
  } while (0)

constexpr uint32_t kRate = 44100;
constexpr uint32_t kBlock = 128;

struct Ev {
  uint32_t frame;  // block start the event landed on
  uint8_t note, vel;
};

// Runs the arpeggiator for `seconds` in blocks, collecting what it emits.
std::vector<Ev> run(Arpeggiator& arp, double seconds, float bpm = 120.0f, uint32_t* clock = nullptr) {
  std::vector<Ev> out;
  uint32_t t = clock ? *clock : 0;
  const uint32_t end = t + static_cast<uint32_t>(seconds * kRate);
  for (; t < end; t += kBlock)
    arp.advance(kBlock, bpm, kRate, [&](uint8_t n, uint8_t v) { out.push_back({t, n, v}); });
  if (clock) *clock = t;
  return out;
}

std::vector<int> ons(const std::vector<Ev>& evs) {
  std::vector<int> n;
  for (const Ev& e : evs)
    if (e.vel) n.push_back(e.note);
  return n;
}

bool starts(const std::vector<int>& got, const std::vector<int>& want) {
  if (got.size() < want.size()) return false;
  for (size_t i = 0; i < want.size(); ++i)
    if (got[i] != want[i]) return false;
  return true;
}

void hold(Arpeggiator& a, std::initializer_list<int> notes) {
  for (int n : notes) a.noteOn(static_cast<uint8_t>(n), 100);
}

void testModes() {
  using M = Arpeggiator::Mode;
  {
    Arpeggiator a;
    a.configure(M::Up, 1, 1, 0.5f);
    hold(a, {67, 60, 64});
    CHECK(starts(ons(run(a, 1.0)), {60, 64, 67, 60, 64, 67}));
  }
  {
    Arpeggiator a;
    a.configure(M::Up, 1, 2, 0.5f);
    hold(a, {60, 64, 67});
    CHECK(starts(ons(run(a, 1.0)), {60, 64, 67, 72, 76, 79, 60}));
  }
  {
    Arpeggiator a;
    a.configure(M::Down, 1, 2, 0.5f);
    hold(a, {60, 64, 67});
    CHECK(starts(ons(run(a, 1.0)), {79, 76, 72, 67, 64, 60, 79}));
  }
  {
    Arpeggiator a;
    a.configure(M::UpDown, 1, 1, 0.5f);
    hold(a, {60, 64, 67});
    CHECK(starts(ons(run(a, 1.0)), {60, 64, 67, 64, 60, 64, 67}));
  }
  {
    Arpeggiator a;  // one note, up-down: no stall
    a.configure(M::UpDown, 1, 1, 0.5f);
    hold(a, {60});
    CHECK(starts(ons(run(a, 0.5)), {60, 60, 60}));
  }
  {
    Arpeggiator a;
    a.configure(M::Played, 1, 1, 0.5f);
    hold(a, {67, 60, 64});
    CHECK(starts(ons(run(a, 1.0)), {67, 60, 64, 67}));
  }
  {
    Arpeggiator a;
    a.configure(M::Random, 1, 2, 0.5f);
    hold(a, {60, 64});
    const std::vector<int> n = ons(run(a, 4.0));
    bool ok = n.size() > 20;
    for (int x : n) ok = ok && (x == 60 || x == 64 || x == 72 || x == 76);
    CHECK(ok);
  }
}

void testTiming() {
  Arpeggiator a;
  a.configure(Arpeggiator::Mode::Up, 1, 1, 0.5f);
  hold(a, {60, 64});
  const std::vector<Ev> evs = run(a, 2.0, 120.0f);
  // 16ths at 120 bpm: 8 a second, the first at once.
  CHECK(ons(evs).size() == 16);
  CHECK(!evs.empty() && evs[0].frame == 0 && evs[0].vel == 100);
  // Strictly alternating on/off; each off about half a step (2756 frames)
  // after its on and each on a step (5512.5 frames) after the first, to a block.
  bool alt = true, gate = true, step = true;
  for (size_t i = 0; i + 1 < evs.size(); ++i) {
    alt = alt && ((evs[i].vel != 0) != (evs[i + 1].vel != 0));
    if (evs[i].vel && !evs[i + 1].vel) {
      const int d = static_cast<int>(evs[i + 1].frame - evs[i].frame) - 2756;
      gate = gate && std::abs(d) <= static_cast<int>(kBlock);  // steps and gates land on blocks
    }
  }
  std::vector<uint32_t> onFrames;
  for (const Ev& e : evs)
    if (e.vel) onFrames.push_back(e.frame);
  for (size_t i = 1; i < onFrames.size(); ++i) {
    const double ideal = i * 5512.5;
    step = step && onFrames[i] >= ideal - 1 && onFrames[i] <= ideal + kBlock;
  }
  CHECK(alt);
  CHECK(gate);
  CHECK(step);

  // Triplet 8ths (4/3 of a 16th) at 90 bpm: 3 a beat, 4.5 a second.
  Arpeggiator t;
  t.configure(Arpeggiator::Mode::Up, 4.0f / 3.0f, 1, 0.5f);
  hold(t, {60});
  CHECK(ons(run(t, 4.0, 90.0f)).size() == 18);
}

void testRelease() {
  Arpeggiator a;
  a.configure(Arpeggiator::Mode::Up, 1, 1, 1.0f);  // full gate: a note always sounds
  hold(a, {60, 64});
  uint32_t clock = 0;
  run(a, 0.3, 120.0f, &clock);
  CHECK(a.sounding() >= 0);
  a.noteOff(60);
  a.noteOff(64);
  const std::vector<Ev> after = run(a, 1.0, 120.0f, &clock);
  CHECK(after.size() == 1 && after[0].vel == 0);  // just the last note off
  CHECK(a.sounding() < 0);

  // Releasing one key drops it from the pattern.
  hold(a, {60, 64, 67});
  a.noteOff(64);
  CHECK(starts(ons(run(a, 1.0, 120.0f, &clock)), {60, 67, 60, 67}));
}

void testLatch() {
  Arpeggiator a;
  a.configure(Arpeggiator::Mode::Up, 1, 1, 0.5f);
  a.setLatch(true);
  hold(a, {60, 64});
  a.noteOff(60);
  a.noteOff(64);
  uint32_t clock = 0;
  CHECK(starts(ons(run(a, 1.0, 120.0f, &clock)), {60, 64, 60, 64}));  // keeps playing
  hold(a, {67});  // fresh chord: replaces the latched one
  CHECK(starts(ons(run(a, 0.5, 120.0f, &clock)), {67, 67}));
  hold(a, {72});  // added while 67 is down: joins it
  CHECK(a.held() == 2);
  a.noteOff(67);
  a.noteOff(72);
  a.setLatch(false);  // nothing down: stops
  CHECK(a.held() == 0);
  const std::vector<Ev> rest = run(a, 0.5, 120.0f, &clock);
  CHECK(ons(rest).empty());
}

void testClear() {
  Arpeggiator a;
  a.configure(Arpeggiator::Mode::Up, 1, 1, 1.0f);
  hold(a, {60});
  run(a, 0.1);
  int offs = 0;
  a.clear([&](uint8_t, uint8_t v) { offs += v == 0; });
  CHECK(offs == 1 && a.held() == 0 && a.sounding() < 0);
}

// Through SynthSource: plays while held, goes quiet after release, and
// switching it off mid-note leaves nothing hanging.
void testInSynth() {
  static Engine engine;
  static SynthSource synth;
  engine.setSynth(&synth);
  engine.setSource(Engine::Source::Synth);
  int16_t l[Engine::kBlock], r[Engine::kBlock];
  auto render = [&](double seconds, int32_t* peak = nullptr) {
    for (uint32_t i = 0; i < seconds * kRate / Engine::kBlock; ++i) {
      engine.render(l, r);
      if (peak)
        for (size_t j = 0; j < Engine::kBlock; ++j) *peak = std::max<int32_t>(*peak, std::abs(l[j]));
    }
  };

  synth.setTempo(120);
  synth.setArp(true, Arpeggiator::Mode::Up, 1, 2, 0.5f);
  synth.post(midi::Event::noteOn(0, 60, 100));
  synth.post(midi::Event::noteOn(0, 64, 100));
  int32_t peak = 0;
  render(1.0, &peak);
  CHECK(peak > 1000);
  synth.post(midi::Event::noteOff(0, 60));
  synth.post(midi::Event::noteOff(0, 64));
  render(4.0);
  CHECK(synth.synth().notesPlaying() == 0);

  // Off while a note sounds: released, and keys play directly again.
  synth.setArp(true, Arpeggiator::Mode::Up, 1, 1, 1.0f);
  synth.post(midi::Event::noteOn(0, 60, 100));
  render(0.2);
  synth.setArp(false);
  render(4.0);
  CHECK(synth.synth().notesPlaying() == 0);
  synth.post(midi::Event::noteOff(0, 60));  // the late key-up: harmless
  synth.post(midi::Event::noteOn(0, 67, 100));
  render(0.2);
  CHECK(synth.synth().notesPlaying() == 1);
  synth.post(midi::Event::noteOff(0, 67));
  render(4.0);
  CHECK(synth.synth().notesPlaying() == 0);
}
}  // namespace

int main() {
  testModes();
  testTiming();
  testRelease();
  testLatch();
  testClear();
  testInSynth();
  if (failures) {
    std::fprintf(stderr, "arp_test: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("arp_test: ok\n");
  return 0;
}
