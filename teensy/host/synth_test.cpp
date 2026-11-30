// Host test for the synth + MIDI path: parser -> queue -> SynthSource ->
// Engine (Source::Synth). Plays a C major arpeggio and checks it is audible,
// that every note releases, and that running status works. With --pcm it
// writes raw PCM (s16le, stereo, 44.1 kHz) to stdout:
//   ./build/synth_test --pcm | ffplay -f s16le -ar 44100 -ch_layout stereo -nodisp -
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "engine.h"
#include "midi_parser.h"
#include "synth_source.h"
#include <algorithm>

namespace {
int failures = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      failures++;                                                     \
    }                                                                 \
  } while (0)

bool pcm = false;
int32_t peak = 0;

void block(Engine& engine) {
  int16_t l[Engine::kBlock], r[Engine::kBlock];
  engine.render(l, r);
  int16_t inter[Engine::kBlock * 2];
  for (size_t i = 0; i < Engine::kBlock; ++i) {
    inter[2 * i] = l[i];
    inter[2 * i + 1] = r[i];
    if (std::abs(l[i]) > peak) peak = std::abs(l[i]);
  }
  if (pcm) fwrite(inter, sizeof(inter), 1, stdout);
}

void testParser() {
  midi::Parser p(midi::Source::Bridge);
  midi::Event e;
  // note on, then running-status note on, with a real-time clock byte inside
  const uint8_t bytes[] = {0x91, 60, 100, 64, 0xF8, 90};
  int got = 0;
  for (uint8_t b : bytes) {
    if (p.feed(b, e)) {
      got++;
      CHECK(e.type == midi::Type::NoteOn);
      CHECK(e.channel == 1);
      CHECK(e.source == midi::Source::Bridge);
    }
  }
  CHECK(got == 2);
  CHECK(e.data1 == 64 && e.data2 == 90);

  // SysEx is skipped, then a pitch bend parses
  const uint8_t more[] = {0xF0, 0x43, 0x00, 0xF7, 0xE0, 0x00, 0x40};
  got = 0;
  for (uint8_t b : more) if (p.feed(b, e)) got++;
  CHECK(got == 1);
  CHECK(e.type == midi::Type::PitchBend && e.bend() == 0);
  CHECK(midi::Event::pitchBend(0, -8192).bend() == -8192);
  CHECK(midi::Event::pitchBend(0, 8191).bend() == 8191);
}

void testSynthThroughEngine() {
  static SynthSource synth;
  static Engine engine;
  engine.setSynth(&synth);
  engine.setSource(Engine::Source::Synth);
  midi::Parser parser(midi::Source::Bridge);
  midi::Event e;

  for (int b = 0; b < 10; ++b) block(engine);
  CHECK(peak == 0);  // silent before any note

  const uint8_t notes[] = {60, 64, 67, 72};
  for (uint8_t n : notes) {
    const uint8_t on[] = {0x90, n, 100};
    for (uint8_t x : on) if (parser.feed(x, e)) CHECK(synth.post(e));
    for (int b = 0; b < 30; ++b) block(engine);
    const uint8_t off[] = {0x80, n, 0};
    for (uint8_t x : off) if (parser.feed(x, e)) CHECK(synth.post(e));
    for (int b = 0; b < 30; ++b) block(engine);
  }
  CHECK(peak > 1000);  // audible

  for (int b = 0; b < 400; ++b) block(engine);  // ~1.2 s of release
  CHECK(synth.synth().notesPlaying() == 0);
  CHECK(synth.queue().dropped() == 0);
  std::fprintf(stderr, "synth: peak %d\n", peak);
}
// ---- Sound shaping. A plain sine voice (algorithm 32, only OP1 sounding,
// no velocity or key scaling) makes the output easy to measure.

void sineVoice(uint8_t v[155]) {
  std::memset(v, 0, 155);
  for (int op = 0; op < 6; ++op) {
    uint8_t* o = v + op * 21;
    o[0] = o[1] = o[2] = o[3] = 99;  // rates
    o[4] = o[5] = o[6] = 99;         // levels; L4 = 0
    o[16] = op == 5 ? 99 : 0;        // output level: OP1 only
    o[18] = 1;                       // coarse 1
    o[20] = 7;                       // no detune
  }
  for (int i = 0; i < 4; ++i) v[126 + i] = 99, v[130 + i] = 50;  // flat pitch EG
  v[134] = 31;                       // algorithm 32
  v[136] = 1;                        // osc key sync
  v[137] = 35;                       // LFO speed
  v[144] = 24;                       // no transpose
}

constexpr float kBlockSec = SynthSource::kBlock / 44100.0f;

// Renders seconds of audio; returns each block's peak, appends samples.
std::vector<float> run(SynthSource& s, float seconds, std::vector<int16_t>* samples = nullptr) {
  std::vector<float> peaks;
  int16_t l[SynthSource::kBlock], r[SynthSource::kBlock];
  for (int b = 0; b < static_cast<int>(seconds / kBlockSec + 0.5f); ++b) {
    s.render(l, r);
    int pk = 0;
    for (int16_t x : l) pk = std::max(pk, std::abs(static_cast<int>(x)));
    peaks.push_back(static_cast<float>(pk));
    if (samples) samples->insert(samples->end(), l, l + SynthSource::kBlock);
  }
  return peaks;
}

float db(float a, float ref) { return 20.0f * std::log10((a + 1e-3f) / ref); }

// First block index where pred(level in dB re ref) holds, as seconds.
template <typename P>
float firstTime(const std::vector<float>& p, float ref, P pred) {
  for (size_t i = 0; i < p.size(); ++i)
    if (pred(db(p[i], ref))) return (i + 1) * kBlockSec;
  return -1.0f;
}

// Frequency from rising zero crossings, interpolated.
std::vector<float> periods(const std::vector<int16_t>& x) {
  std::vector<float> out;
  float last = -1.0f;
  for (size_t i = 1; i < x.size(); ++i) {
    if (x[i - 1] < 0 && x[i] >= 0) {
      float t = (i - 1) + static_cast<float>(-x[i - 1]) / (x[i] - x[i - 1]);
      if (last >= 0) out.push_back(t - last);
      last = t;
    }
  }
  return out;
}
float meanHz(const std::vector<int16_t>& x) {
  auto p = periods(x);
  float sum = 0;
  for (float v : p) sum += v;
  return p.empty() ? 0.0f : 44100.0f * p.size() / sum;
}

bool near(float got, float want, float tol) { return std::fabs(got - want) <= want * tol; }

void testAdsr() {
  static SynthSource s;
  uint8_t v[155];
  sineVoice(v);
  s.synth().loadVoice(v);
  CHECK(s.setAdsr(0.1f, 0.2f, 0.5f, 0.4f));
  CHECK(s.post(midi::Event::noteOn(0, 69, 127)));
  auto held = run(s, 1.0f);
  float top = *std::max_element(held.begin(), held.end());
  float attack = firstTime(held, top, [](float d) { return d > -1.0f; });
  std::vector<float> after(held.begin() + static_cast<size_t>(attack / kBlockSec), held.end());
  float sustain = db(held.back(), top);
  float decay = attack + firstTime(after, top, [&](float d) { return d < sustain + 1.0f; });
  CHECK(s.post(midi::Event::noteOff(0, 69)));
  auto rel = run(s, 1.5f);
  float release = firstTime(rel, top, [](float d) { return d < -60.0f; });
  std::fprintf(stderr, "adsr: peak %.0f, attack %.3f s, decay ends %.3f s, sustain %.1f dB, release %.3f s\n",
               top, attack, decay, sustain, release);
  CHECK(top > 3000);  // one operator: Dexed leaves headroom for 16 voices
  CHECK(near(attack, 0.1f, 0.4f));
  CHECK(near(decay, 0.3f, 0.4f));            // attack + decay
  CHECK(std::fabs(sustain - (-6.0f)) < 1.5f);  // 0.5 amplitude
  CHECK(release > 0 && near(release, 0.4f, 0.4f));

  // Changing sustain on a held note glides there without restarting it.
  CHECK(s.post(midi::Event::noteOn(0, 69, 127)));
  auto a = run(s, 0.6f);
  float before = a.back();
  CHECK(s.setAdsr(0.1f, 0.2f, 0.25f, 0.4f));
  auto b = run(s, 0.6f);
  float maxAfter = *std::max_element(b.begin(), b.end());
  std::fprintf(stderr, "adsr: sustain 0.5 -> 0.25: %.1f dB -> %.1f dB\n", db(before, top),
               db(b.back(), top));
  CHECK(maxAfter <= before * 1.05f);                // no new attack
  CHECK(std::fabs(db(b.back(), top) - (-12.0f)) < 1.5f);
  CHECK(s.post(midi::Event::noteOff(0, 69)));
  run(s, 1.0f);

  // clearAdsr: back to the voice's own (instant, full) envelope.
  CHECK(s.clearAdsr());
  CHECK(s.post(midi::Event::noteOn(0, 69, 127)));
  auto c = run(s, 0.05f);
  CHECK(db(c[2], top) > -1.0f);
  CHECK(s.post(midi::Event::noteOff(0, 69)));
  run(s, 0.5f);
  CHECK(s.settings().dropped() == 0);
}

void testModulation() {
  static SynthSource s;
  uint8_t v[155];
  sineVoice(v);
  s.synth().loadVoice(v);
  CHECK(s.post(midi::Event::noteOn(0, 69, 127)));
  std::vector<int16_t> x;
  run(s, 0.2f);
  run(s, 0.5f, &x);
  float hz = meanHz(x);
  std::fprintf(stderr, "plain: %.1f Hz\n", hz);
  CHECK(near(hz, 440.0f, 0.01f));

  // Tune: +12 semitones doubles the frequency, on the held note.
  CHECK(s.setTune(12.0f));
  x.clear();
  run(s, 0.05f);
  run(s, 0.5f, &x);
  CHECK(near(meanHz(x), 880.0f, 0.01f));
  CHECK(s.setTune(0.0f));

  // Tremolo: level swings; vibrato: period swings.
  CHECK(s.setTremolo(5.0f, 1.0f));
  auto t = run(s, 1.0f);
  float tmin = *std::min_element(t.begin() + 20, t.end()), tmax = *std::max_element(t.begin(), t.end());
  std::fprintf(stderr, "tremolo: swing %.1f dB\n", db(tmax, tmin));
  CHECK(db(tmax, tmin) > 6.0f);
  CHECK(s.setTremolo(5.0f, 0.0f));

  CHECK(s.setVibrato(5.0f, 1.0f));
  x.clear();
  run(s, 1.0f, &x);
  auto p = periods(x);
  float pmin = *std::min_element(p.begin(), p.end()), pmax = *std::max_element(p.begin(), p.end());
  float semis = 12.0f * std::log2(pmax / pmin) / 2.0f;
  std::fprintf(stderr, "vibrato: +/-%.2f semitones\n", semis);
  CHECK(semis > 1.0f && semis < 2.2f);
  CHECK(s.setVibrato(5.0f, 0.0f));
  CHECK(s.post(midi::Event::noteOff(0, 69)));
  run(s, 0.5f);

  // Filter: a 2 kHz sine through a 200 Hz low-pass loses well over 20 dB.
  CHECK(s.post(midi::Event::noteOn(0, 95, 127)));
  auto open = run(s, 0.3f);
  CHECK(s.setFilter(200.0f, 0.0f));
  auto shut = run(s, 0.3f);
  std::fprintf(stderr, "filter: 200 Hz on 2 kHz: %.1f dB\n", db(shut.back(), open.back()));
  CHECK(db(shut.back(), open.back()) < -20.0f);
  CHECK(s.setFilter(8000.0f, 0.0f));  // well above 2 kHz: passes
  auto pass = run(s, 0.3f);
  std::fprintf(stderr, "filter: 8 kHz on 2 kHz: %.1f dB\n", db(pass.back(), open.back()));
  CHECK(std::fabs(db(pass.back(), open.back())) < 3.0f);
  CHECK(s.setFilter(20000.0f));
  CHECK(s.post(midi::Event::noteOff(0, 95)));
  run(s, 0.5f);

  // Glide, mono: C4 -> C5 legato takes about the glide time.
  CHECK(s.setMono(true));
  CHECK(s.setGlide(0.5f));
  CHECK(s.post(midi::Event::noteOn(0, 60, 127)));
  run(s, 0.3f);
  CHECK(s.post(midi::Event::noteOn(0, 72, 127)));
  x.clear();
  run(s, 0.1f, &x);
  float early = meanHz(x);
  run(s, 0.6f);
  x.clear();
  run(s, 0.2f, &x);
  float late = meanHz(x);
  std::fprintf(stderr, "glide: %.0f Hz after 0.1 s, %.0f Hz after 0.8 s\n", early, late);
  CHECK(early > 270.0f && early < 500.0f);
  CHECK(near(late, 523.25f, 0.01f));
  CHECK(s.post(midi::Event::noteOff(0, 72)));
  CHECK(s.post(midi::Event::noteOff(0, 60)));
  run(s, 0.5f);
  CHECK(s.synth().notesPlaying() == 0);
}

void testBrightness() {
  // On the default FM piano, 0.5 is the voice as programmed and 0 removes
  // the modulators. Compared on fresh notes: by the sustain the piano's own
  // modulator envelopes have fallen to 0, so there is nothing left to scale.
  static SynthSource a, b;
  auto note = [](SynthSource& s, std::vector<int16_t>& x) {
    x.clear();
    s.post(midi::Event::noteOn(0, 60, 100));
    run(s, 0.3f, &x);
    s.post(midi::Event::noteOff(0, 60));
    run(s, 2.0f);
  };
  std::vector<int16_t> xa, xb;
  CHECK(b.setBrightness(0.5f));
  note(a, xa);
  note(b, xb);
  CHECK(xa == xb);
  CHECK(b.setBrightness(0.0f));
  note(a, xa);
  note(b, xb);
  CHECK(xa != xb);
  // Brightness 0 leaves only the carriers' sines: far fewer zero crossings.
  size_t ca = periods(xa).size(), cb = periods(xb).size();
  std::fprintf(stderr, "brightness: zero crossings %zu at 0.5, %zu at 0\n", ca, cb);
  CHECK(cb < ca);
}
}  // namespace

int main(int argc, char** argv) {
  pcm = argc > 1 && std::strcmp(argv[1], "--pcm") == 0;
  testParser();
  testSynthThroughEngine();
  testAdsr();
  testModulation();
  testBrightness();
  if (failures) return 1;
  std::fprintf(stderr, "synth_test: all passed\n");
  return 0;
}
