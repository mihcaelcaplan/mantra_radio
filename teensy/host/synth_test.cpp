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
  std::fprintf(stderr, "tremolo: peak %.0f, trough %.0f\n", tmax, tmin);
  CHECK(tmax > 2.0f * tmin);  // over 6 dB (the trough reaches 0 at depth 1)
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
void testAlgorithmAndFeedback() {
  // OP1 and OP2 both at full level, same frequency. Algorithm 32: both are
  // carriers (two sines, in phase). Algorithm 1: OP2 modulates OP1.
  static SynthSource s;
  uint8_t v[155];
  sineVoice(v);
  v[4 * 21 + 16] = 99;  // OP2 level
  s.synth().loadVoice(v);
  auto note = [&](std::vector<int16_t>& x) {
    x.clear();
    s.post(midi::Event::noteOn(0, 57, 127));
    run(s, 0.2f, &x);
    s.post(midi::Event::noteOff(0, 57));
    run(s, 0.5f);
  };
  std::vector<int16_t> a32, a1, fb7, fbVoice;
  note(a32);
  CHECK(s.setAlgorithm(1));
  note(a1);
  size_t c32 = periods(a32).size(), c1 = periods(a1).size();
  std::fprintf(stderr, "algorithm: zero crossings %zu (32), %zu (1)\n", c32, c1);
  CHECK(c1 > c32 * 2);  // FM: many more partials

  // The ADSR follows the algorithm's carriers: in algorithm 1 that is OP1
  // (and OP3, silent here), not OP2.
  CHECK(s.setAdsr(0.2f, 0.1f, 1.0f, 0.1f));
  std::vector<int16_t> slow;
  note(slow);
  int early = 0;
  for (size_t i = 0; i < 441; ++i) early = std::max(early, std::abs(static_cast<int>(slow[i])));
  std::fprintf(stderr, "algorithm 1 + adsr: first 10 ms peak %d\n", early);
  CHECK(early < 500);  // still in its 0.2 s attack
  CHECK(s.clearAdsr());

  // Algorithm 7: OP4 modulates OP3 but adds into the modulation bus, which
  // upstream's carrier test mistook for a carrier and gave the ADSR. The
  // modulator must keep its own (instant) envelope, so the timbre during a
  // slow attack already matches the sustained one.
  sineVoice(v);
  v[5 * 21 + 16] = 0;                       // OP1 off
  v[3 * 21 + 16] = 99, v[2 * 21 + 16] = 99;  // OP3 carrier, OP4 modulator
  v[134] = 6;                                // algorithm 7
  s.synth().loadVoice(v);
  CHECK(s.setAlgorithm(-1));
  CHECK(s.setAdsr(0.4f, 0.1f, 1.0f, 0.1f));
  s.post(midi::Event::noteOn(0, 57, 127));
  std::vector<int16_t> rising, held;
  run(s, 0.1f);
  run(s, 0.1f, &rising);
  run(s, 0.6f);
  run(s, 0.1f, &held);
  s.post(midi::Event::noteOff(0, 57));
  run(s, 0.5f);
  size_t cr = periods(rising).size(), ch = periods(held).size();
  std::fprintf(stderr, "algorithm 7 + adsr: zero crossings %zu rising, %zu held\n", cr, ch);
  CHECK(cr * 10 >= ch * 8);
  CHECK(s.clearAdsr());

  // Feedback on OP6 (algorithm 32 feeds back OP6); OP6 alone sounding.
  sineVoice(v);
  v[16] = 99, v[5 * 21 + 16] = 0;  // OP6 on, OP1 off
  s.synth().loadVoice(v);
  CHECK(s.setAlgorithm(-1));
  note(fbVoice);
  CHECK(s.setFeedback(7));
  note(fb7);
  CHECK(fb7 != fbVoice);
  CHECK(s.setFeedback(-1));
  std::vector<int16_t> back;
  note(back);
  CHECK(back == fbVoice);
}

void testVoiceStealing() {
  // 16 voices held, a 17th steals the oldest (note 40). Releasing the rest
  // must leave nothing playing. Upstream stole the wrong voice and left
  // note 40 held with no key down.
  static SynthSource s;
  for (uint8_t n = 40; n < 56; ++n) s.post(midi::Event::noteOn(0, n, 100));
  run(s, 0.05f);
  s.post(midi::Event::noteOn(0, 70, 100));
  run(s, 0.05f);
  for (uint8_t n = 41; n < 56; ++n) s.post(midi::Event::noteOff(0, n));
  s.post(midi::Event::noteOff(0, 70));
  run(s, 3.0f);
  std::fprintf(stderr, "stealing: %u notes left after release\n", s.synth().notesPlaying());
  CHECK(s.synth().notesPlaying() == 0);
}

void testGlideSurvivesSettings() {
  // A setting change mid-glide used to snap the note to its target.
  static SynthSource s;
  uint8_t v[155];
  sineVoice(v);
  s.synth().loadVoice(v);
  CHECK(s.setMono(true));
  CHECK(s.setGlide(1.0f));
  s.post(midi::Event::noteOn(0, 60, 127));
  run(s, 0.3f);
  s.post(midi::Event::noteOn(0, 72, 127));
  run(s, 0.1f);
  CHECK(s.setBrightness(0.6f));  // refreshes the voice
  std::vector<int16_t> x;
  run(s, 0.1f, &x);
  float hz = meanHz(x);
  std::fprintf(stderr, "glide after a refresh: %.0f Hz\n", hz);
  CHECK(hz > 280.0f && hz < 450.0f);
  s.post(midi::Event::noteOff(0, 72));
  s.post(midi::Event::noteOff(0, 60));
}

void testEffectsInSource() {
  static SynthSource s;
  int16_t l[SynthSource::kBlock], r[SynthSource::kBlock];
  s.post(midi::Event::noteOn(0, 60, 100));
  bool same = true;
  for (int b = 0; b < 20; ++b) {
    s.render(l, r);
    same = same && std::memcmp(l, r, sizeof(l)) == 0;
  }
  CHECK(same);  // effects off: mono copied to both sides
  CHECK(s.setReverb(0.6f, 0.4f));
  CHECK(s.setChorus(0.8f, 0.5f));
  CHECK(s.setDelay(0.2f, 0.4f, 0.3f));
  same = true;
  for (int b = 0; b < 100; ++b) {
    s.render(l, r);
    same = same && std::memcmp(l, r, sizeof(l)) == 0;
  }
  CHECK(!same);
  // CC 91 = 0 etc. turn them off again; after the tails, back to mono.
  s.post(midi::Event::cc(0, 91, 0));
  s.post(midi::Event::cc(0, 93, 0));
  s.post(midi::Event::cc(0, 94, 0));
  for (int b = 0; b < 3; ++b) s.render(l, r);
  CHECK(std::memcmp(l, r, sizeof(l)) == 0);
  s.post(midi::Event::noteOff(0, 60));
}

void testDelaySync() {
  // A dotted eighth left and a quarter right at 100 BPM: 0.45 s and 0.6 s.
  // An impulse-like note: the sine voice with a 5 ms envelope.
  static SynthSource s;
  uint8_t v[155];
  sineVoice(v);
  s.synth().loadVoice(v);
  CHECK(s.setAdsr(0.0f, 0.005f, 0.0f, 0.005f));
  CHECK(s.setTempo(100.0f));
  CHECK(s.setDelaySync(3.0f, 4.0f, 0.0f, 1.0f));
  std::vector<int16_t> ls, rs;
  int16_t l[SynthSource::kBlock], r[SynthSource::kBlock];
  s.render(l, r);  // let the level ramp in
  s.post(midi::Event::noteOn(0, 69, 127));
  for (int b = 0; b < 300; ++b) {
    s.render(l, r);
    ls.insert(ls.end(), l, l + SynthSource::kBlock);
    rs.insert(rs.end(), r, r + SynthSource::kBlock);
  }
  // Echo onset: first sample above half the direct note's peak, after it.
  auto onset = [](const std::vector<int16_t>& x) {
    int pk = 0;
    for (size_t i = 0; i < 2000; ++i) pk = std::max(pk, std::abs(static_cast<int>(x[i])));
    for (size_t i = 4000; i < x.size(); ++i)
      if (std::abs(static_cast<int>(x[i])) > pk / 2) return i / 44100.0f;
    return -1.0f;
  };
  float tl = onset(ls), tr = onset(rs);
  std::fprintf(stderr, "delay sync @100 BPM: echoes at %.3f s (3/16), %.3f s (4/16)\n", tl, tr);
  CHECK(std::fabs(tl - 0.45f) < 0.01f);
  CHECK(std::fabs(tr - 0.60f) < 0.01f);
}
void testNoStaleTailsAfterIdle() {
  // Reverb and delay ringing, then another source plays (idle) and the
  // synth comes back with no notes: silence, not the old tail.
  static SynthSource s;
  CHECK(s.setReverb(0.9f, 0.8f));
  CHECK(s.setDelay(0.4f, 0.8f, 0.8f));
  s.post(midi::Event::noteOn(0, 60, 127));
  run(s, 0.3f);
  s.post(midi::Event::noteOff(0, 60));
  // Let the voice itself finish; the long delay and reverb are still ringing.
  std::vector<float> tail;
  for (int i = 0; i < 2000 && (tail.empty() || s.synth().notesPlaying() > 0); ++i) tail = run(s, kBlockSec);
  CHECK(s.synth().notesPlaying() == 0);
  CHECK(tail.back() > 50.0f);  // the effects are audibly ringing now
  for (int i = 0; i < 100; ++i) s.idle();  // another source plays
  auto back = run(s, 1.0f);
  float pk = *std::max_element(back.begin(), back.end());
  std::fprintf(stderr, "switch-back after idle: peak %.0f\n", pk);
  CHECK(pk < 50.0f);  // no stale tail
}
}  // namespace

int main(int argc, char** argv) {
  pcm = argc > 1 && std::strcmp(argv[1], "--pcm") == 0;
  testParser();
  testSynthThroughEngine();
  testAdsr();
  testModulation();
  testBrightness();
  testAlgorithmAndFeedback();
  testVoiceStealing();
  testGlideSurvivesSettings();
  testEffectsInSource();
  testDelaySync();
  testNoStaleTailsAfterIdle();
  if (failures) return 1;
  std::fprintf(stderr, "synth_test: all passed\n");
  return 0;
}
