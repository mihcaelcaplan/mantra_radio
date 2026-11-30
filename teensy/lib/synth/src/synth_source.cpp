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

void SynthSource::render(int16_t* left, int16_t* right) {
  midi::Event e;
  while (queue_.pop(e)) apply(e);
  synth_.render(left, kBlock);
  std::memcpy(right, left, kBlock * sizeof(int16_t));
}
