#include "fm_synth.h"

#include <cstring>

#include "dexed/dexed.h"

FmSynth::FmSynth(uint32_t sampleRate) : dx_(new Dexed(static_cast<int>(sampleRate))) {
  // PluginFx leaves these unset; MicroDexed sets them from its config.
  dx_->fx.Cutoff = 1.0f;  // filter open
  dx_->fx.Reso = 0.0f;
  dx_->fx.Gain = 1.0f;

  dx_->setPBController(2, 0);      // +/- 2 semitones
  dx_->setMWController(50, 1, 0);  // mod wheel -> pitch (vibrato)
  dx_->setFCController(50, 0, 0);
  dx_->setBCController(50, 0, 0);
  dx_->setATController(50, 0, 0);
  dx_->setOPs(0x3f);
  dx_->doRefreshVoice();
  dx_->activate();
}

FmSynth::~FmSynth() { delete dx_; }

void FmSynth::noteOn(uint8_t note, uint8_t velocity) {
  if (velocity == 0) {
    noteOff(note);
    return;
  }
  dx_->keydown(note & 0x7f, velocity & 0x7f);
}

void FmSynth::noteOff(uint8_t note) { dx_->keyup(note & 0x7f); }

void FmSynth::controlChange(uint8_t cc, uint8_t value) {
  value &= 0x7f;
  Controllers& c = dx_->controllers;
  switch (cc) {
    case 1:  c.modwheel_cc = value; c.refresh(); break;
    case 2:  c.breath_cc = value;   c.refresh(); break;
    case 4:  c.foot_cc = value;     c.refresh(); break;
    case 7:  setVolume(value / 100.0f); break;
    case 64:
      dx_->setSustain(value > 63);
      if (!dx_->getSustain()) {
        // Release notes that were only held by the pedal (as MicroDexed does).
        for (uint8_t i = 0; i < dx_->getMaxNotes(); i++) {
          ProcessorVoice& v = dx_->voices[i];
          if (v.sustained && !v.keydown) {
            v.dx7_note->keyup();
            v.sustained = false;
          }
        }
      }
      break;
    case 120: panic(); break;          // all sound off
    case 121: dx_->resetControllers(); break;
    case 123: allNotesOff(); break;
    default: break;
  }
}

void FmSynth::pitchBend(int16_t value) {
  dx_->controllers.values_[kControllerPitch] = value + 0x2000;  // -> 0..16383
}

void FmSynth::aftertouch(uint8_t pressure) {
  dx_->controllers.aftertouch_cc = pressure & 0x7f;
  dx_->controllers.refresh();
}

void FmSynth::allNotesOff() { dx_->notesOff(); }
void FmSynth::panic() { dx_->panic(); }

bool FmSynth::loadVoice(const uint8_t vced[155]) {
  uint8_t buf[155];
  std::memcpy(buf, vced, 155);
  return dx_->loadVoiceParameters(buf);
}

bool FmSynth::loadPackedVoice(const uint8_t packed[128]) {
  uint8_t in[128];
  uint8_t out[156];
  std::memcpy(in, packed, 128);
  if (!dx_->decodeVoice(in, out)) return false;
  return dx_->loadVoiceParameters(out);
}

void FmSynth::setVolume(float v) {
  if (v < 0.0f) v = 0.0f;
  if (v > 1.27f) v = 1.27f;
  dx_->fx.Gain = v;
}

void FmSynth::setPolyphony(uint8_t n) { dx_->setMaxNotes(n); }
uint8_t FmSynth::notesPlaying() { return dx_->getNumNotesPlaying(); }

void FmSynth::render(int16_t* out, size_t n) {
  dx_->getSamples(static_cast<uint16_t>(n), out);
}
