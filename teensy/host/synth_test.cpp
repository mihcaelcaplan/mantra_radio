// Host test for the synth + MIDI path: parser -> queue -> SynthSource ->
// Engine (Source::Synth). Plays a C major arpeggio and checks it is audible,
// that every note releases, and that running status works. With --pcm it
// writes raw PCM (s16le, stereo, 44.1 kHz) to stdout:
//   ./build/synth_test --pcm | ffplay -f s16le -ar 44100 -ch_layout stereo -nodisp -
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "engine.h"
#include "midi_parser.h"
#include "synth_source.h"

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
}  // namespace

int main(int argc, char** argv) {
  pcm = argc > 1 && std::strcmp(argv[1], "--pcm") == 0;
  testParser();
  testSynthThroughEngine();
  if (failures) return 1;
  std::fprintf(stderr, "synth_test: all passed\n");
  return 0;
}
