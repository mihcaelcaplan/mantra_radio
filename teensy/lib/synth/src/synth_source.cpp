#include "synth_source.h"

#include <cstring>

static_assert(SynthSource::kBlock % 64 == 0, "FM core renders in 64-sample chunks");

void SynthSource::apply(const midi::Event& e) {
  if (channel_ != kOmni && e.channel != channel_) return;
  switch (e.type) {
    case midi::Type::NoteOn:          synth_.noteOn(e.data1, e.data2); break;
    case midi::Type::NoteOff:         synth_.noteOff(e.data1); break;
    case midi::Type::ControlChange:   synth_.controlChange(e.data1, e.data2); break;
    case midi::Type::PitchBend:       synth_.pitchBend(e.bend()); break;
    case midi::Type::ChannelPressure: synth_.aftertouch(e.data1); break;
    default: break;  // program change: voice banks come later
  }
}

void SynthSource::apply(const Setting& s) {
  using K = Setting::Kind;
  const float* v = s.v;
  switch (s.kind) {
    case K::Adsr:       synth_.setAdsr(v[0], v[1], v[2], v[3]); break;
    case K::ClearAdsr:  synth_.clearAdsr(); break;
    case K::Filter:     synth_.setFilter(v[0], v[1]); break;
    case K::Brightness: synth_.setBrightness(v[0]); break;
    case K::Vibrato:    synth_.setVibrato(v[0], v[1]); break;
    case K::Tremolo:    synth_.setTremolo(v[0], v[1]); break;
    case K::Glide:      synth_.setGlide(v[0]); break;
    case K::Mono:       synth_.setMono(v[0] != 0.0f); break;
    case K::Tune:       synth_.setTune(v[0]); break;
  }
}

void SynthSource::render(int16_t* left, int16_t* right) {
  Setting s;
  while (settings_.pop(s)) apply(s);
  midi::Event e;
  while (queue_.pop(e)) apply(e);
  synth_.render(left, kBlock);
  std::memcpy(right, left, kBlock * sizeof(int16_t));
}
