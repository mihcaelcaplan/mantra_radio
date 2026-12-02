#include "synth_source.h"

#include <cstring>

static_assert(SynthSource::kBlock % 64 == 0, "FM core renders in 64-sample chunks");

namespace {
int16_t toQ15(float v) {
  v *= 32768.0f;
  if (v > 32767.0f) return 32767;
  if (v < -32768.0f) return -32768;
  return static_cast<int16_t>(v);
}
}  // namespace

void SynthSource::apply(const midi::Event& e) {
  if (channel_ != kOmni && e.channel != channel_) return;
  switch (e.type) {
    case midi::Type::NoteOn:
      if (arpOn_) arp_.noteOn(e.data1, e.data2);
      else synth_.noteOn(e.data1, e.data2);
      break;
    case midi::Type::NoteOff:
      if (arpOn_) arp_.noteOff(e.data1);
      else synth_.noteOff(e.data1);
      break;
    case midi::Type::ControlChange:
      switch (e.data1) {
        case 120:  // all sound off
        case 123:  // all notes off: the arpeggiator's too
          arp_.clear([this](uint8_t n, uint8_t v) { synth_.noteOn(n, v); });
          synth_.controlChange(e.data1, e.data2);
          break;
        case 91: reverb_.set(reverb_.size(), e.data2 / 127.0f); break;
        case 93: chorus_.set(chorus_.rate(), e.data2 / 127.0f); break;
        case 94: delay_.set(delay_.seconds(0), delay_.seconds(1), delay_.feedback(), e.data2 / 127.0f); break;
        default: synth_.controlChange(e.data1, e.data2); break;
      }
      break;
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
    case K::Algorithm:  synth_.setAlgorithm(static_cast<int>(v[0])); break;
    case K::Feedback:   synth_.setFeedback(static_cast<int>(v[0])); break;
    case K::Chorus:     chorus_.set(v[0], v[1]); break;
    case K::Delay:
      sixteenths_[0] = sixteenths_[1] = 0.0f;
      delay_.set(v[0], v[1], v[2]);
      break;
    case K::DelaySync:
      sixteenths_[0] = v[0] > 0.0f ? v[0] : 1.0f;
      sixteenths_[1] = v[1] > 0.0f ? v[1] : 1.0f;
      delay_.set(0.0f, 0.0f, v[2], v[3]);
      syncDelay();
      break;
    case K::Tempo:
      bpm_ = v[0] < 20.0f ? 20.0f : v[0] > 400.0f ? 400.0f : v[0];
      syncDelay();
      break;
    case K::Reverb:     reverb_.set(v[0], v[1]); break;
    case K::Arp: {
      const bool on = v[0] >= 0.0f;
      if (on != arpOn_) {  // notes held under the old routing would hang
        arp_.clear([this](uint8_t n, uint8_t vel) { synth_.noteOn(n, vel); });
        synth_.allNotesOff();
        arpOn_ = on;
      }
      if (on) arp_.configure(static_cast<Arpeggiator::Mode>(static_cast<int>(v[0])), v[1], static_cast<int>(v[2]), v[3]);
      break;
    }
    case K::ArpLatch:   arp_.setLatch(v[0] != 0.0f); break;
  }
}

bool SynthSource::postVoice(const uint8_t* data, bool packed) {
  if (voicePending_.load(std::memory_order_acquire)) return false;
  std::memcpy(voice_, data, packed ? 128 : 155);
  voicePacked_ = packed;
  voicePending_.store(true, std::memory_order_release);
  return true;
}

void SynthSource::applyVoice() {
  if (!voicePending_.load(std::memory_order_acquire)) return;
  if (voicePacked_)
    synth_.loadPackedVoice(voice_);
  else
    synth_.loadVoice(voice_);
  voicePending_.store(false, std::memory_order_release);
}

void SynthSource::syncDelay() {
  if (sixteenths_[0] <= 0.0f) return;
  const float sixteenth = 15.0f / bpm_;  // a beat is a quarter: 60 / bpm / 4
  delay_.set(sixteenths_[0] * sixteenth, sixteenths_[1] * sixteenth, delay_.feedback(), delay_.mix());
}

void SynthSource::idle() {
  idled_ = true;
  applyVoice();
  Setting s;
  while (settings_.pop(s)) apply(s);
  midi::Event e;
  while (queue_.pop(e))
    if (!(e.type == midi::Type::NoteOn && e.data2 > 0)) apply(e);
}

void SynthSource::render(int16_t* left, int16_t* right) {
  if (idled_) {
    // Back from another source: no stale effect tails.
    chorus_.reset();
    delay_.reset();
    reverb_.reset();
    idled_ = false;
  }
  applyVoice();  // before settings and notes, which then apply to it
  Setting s;
  while (settings_.pop(s)) apply(s);
  midi::Event e;
  while (queue_.pop(e)) apply(e);
  if (arpOn_)  // velocity 0 is note off, as FmSynth::noteOn takes it
    arp_.advance(kBlock, bpm_, sampleRate_, [this](uint8_t n, uint8_t v) { synth_.noteOn(n, v); });
  synth_.render(left, kBlock);
  if (!chorus_.active() && !delay_.active() && !reverb_.active()) {
    std::memcpy(right, left, kBlock * sizeof(int16_t));
    return;
  }
  float l[kBlock], r[kBlock];
  for (size_t i = 0; i < kBlock; ++i) l[i] = r[i] = left[i] * (1.0f / 32768.0f);
  chorus_.process(l, r, kBlock);
  delay_.process(l, r, kBlock);
  reverb_.process(l, r, kBlock);
  for (size_t i = 0; i < kBlock; ++i) {
    left[i] = toQ15(l[i]);
    right[i] = toQ15(r[i]);
  }
}
