#include "fm_synth.h"

#include <cmath>
#include <cstring>

#include "dexed/dexed.h"

namespace {

// ---- Voice data layout (see DexedVoiceOPParameters in dexed.h). Operator
// blocks are 21 bytes, OP6 first.
constexpr int kOpSize = 21;
constexpr int kAlgorithm = 134;
constexpr int kFeedback = 135;
constexpr int kLfoSpeed = 137;
constexpr int kLfoDelay = 138;
constexpr int kLfoPitchDepth = 139;
constexpr int kLfoAmpDepth = 140;
constexpr int kLfoWave = 142;
constexpr int kLfoPitchSens = 143;
constexpr int kLfoSine = 4;

float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

// How far apart two positive values are, as a ratio >= 1. Ranks candidates
// the same as |log(a / b)| without calling log: these searches run in the
// audio interrupt.
double ratioErr(double a, double b) {
  a += 1e-4, b += 1e-4;
  return a > b ? a / b : b / a;
}

// ---- Envelope timing, from the arithmetic in dexed/env.cpp. Levels are in
// the envelope's own units: Q24 log2 (1 << 24 is one doubling, 6.02 dB).
// The envelope steps once per 64 samples; its rates are normalised to 44.1 kHz.
constexpr double kStep = 64.0 / 44100.0;               // seconds per env step
constexpr double kDb = (1 << 24) / 6.0205999;          // one dB in level units
constexpr double kSilence = 60.0 * kDb;                // inaudible: -60 dB

// Env level for an EG level (0..99) on an operator with this output level.
double envLevel(int egLevel, int outlevel) {
  int a = ((Env::scaleoutlevel(egLevel) >> 1) << 6) + outlevel - 4256;
  return static_cast<double>((a < 16 ? 16 : a) << 16);
}

// Level increment per step for a rate (0..99), as Env::advance computes it.
double envInc(int rate) {
  int q = (rate * 41) >> 6;
  if (q > 63) q = 63;
  return static_cast<double>((4 + (q & 3)) << (2 + LG_N + (q >> 2)));
}

// Falling stages move linearly in log level: time = distance / inc.
int fallRate(double distance, float seconds) {
  int best = 99;
  double bestErr = 1e30;
  for (int r = 0; r <= 99; ++r) {
    double t = distance / envInc(r) * kStep;
    double err = ratioErr(t, seconds);
    if (err < bestErr) bestErr = err, best = r;
  }
  return best;
}

// Rising stages jump to level 1716 << 16, then move by inc * (17 - doublings)
// per step. Sum that band by band.
double riseTime(int rate, double target) {
  const double inc = envInc(rate);
  double lvl = 1716 << 16;
  double steps = 0;
  while (lvl < target) {
    double band = std::floor(lvl / (1 << 24));
    double end = std::fmin(target, (band + 1) * (1 << 24));
    double perStep = (17 - band) * inc;
    steps += std::ceil((end - lvl) / perStep);
    lvl = end;
  }
  return steps * kStep;
}

int riseRate(double target, float seconds) {
  int best = 99;
  double bestErr = 1e30;
  for (int r = 0; r <= 99; ++r) {
    double t = riseTime(r, target);
    double err = ratioErr(t, seconds);
    if (err < bestErr) bestErr = err, best = r;
  }
  return best;
}

// EG level (0..99) closest to a linear amplitude, relative to level 99.
int egLevelFor(float amplitude, int outlevel) {
  if (amplitude <= 0.0f) return 0;
  if (amplitude >= 1.0f) return 99;
  const double wantDb = 20.0 * std::log10(amplitude);
  const double top = envLevel(99, outlevel);
  int best = 0;
  double bestErr = 1e30;
  for (int l = 0; l <= 99; ++l) {
    double err = std::fabs((envLevel(l, outlevel) - top) / kDb - wantDb);
    if (err < bestErr) bestErr = err, best = l;
  }
  return best;
}

// 0..127 controller value -> 1 ms .. 10 s, exponential.
float ccSeconds(uint8_t v) { return 0.001f * std::pow(10000.0f, v / 127.0f); }

}  // namespace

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
  std::memcpy(patch_, dx_->data, sizeof(patch_));
  dx_->doRefreshVoice();
  dx_->activate();
}

FmSynth::~FmSynth() { delete dx_; }

void FmSynth::noteOn(uint8_t note, uint8_t velocity) {
  if (velocity == 0) {
    noteOff(note);
    return;
  }
  if (dirty_) applySettings();  // a setting sent just before this note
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
    // Sound controllers (General MIDI 2 numbering).
    case 71: setFilter(cutoffHz_, value / 127.0f); break;  // resonance
    case 72:                                              // release
    case 73:                                              // attack
    case 75:                                              // decay
      adsrCC(cc, value);
      break;
    case 74:  // cutoff, 20 Hz .. 20 kHz; 127 = off
      setFilter(20.0f * std::pow(1000.0f, value / 127.0f), dx_->fx.Reso);
      break;
    case 120: panic(); break;          // all sound off
    case 121: dx_->resetControllers(); break;
    case 123: allNotesOff(); break;
    default: break;
  }
}

void FmSynth::adsrCC(uint8_t cc, uint8_t value) {
  Adsr a = adsr_;
  float t = ccSeconds(value);
  if (cc == 73) a.attack = t;
  if (cc == 75) a.decay = t;
  if (cc == 72) a.release = t;
  setAdsr(a.attack, a.decay, a.sustain, a.release);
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
  std::memcpy(patch_, vced, 155);
  dx_->panic();
  applySettings();  // now: notes played before the next render use it
  return true;
}

bool FmSynth::loadPackedVoice(const uint8_t packed[128]) {
  uint8_t in[128];
  uint8_t out[156];
  std::memcpy(in, packed, 128);
  if (!dx_->decodeVoice(in, out)) return false;
  return loadVoice(out);
}

void FmSynth::setVolume(float v) {
  if (v < 0.0f) v = 0.0f;
  if (v > 1.27f) v = 1.27f;
  dx_->fx.Gain = v;
}

void FmSynth::setPolyphony(uint8_t n) { dx_->setMaxNotes(n); }
uint8_t FmSynth::notesPlaying() { return playing_; }

// ---- Sound shaping

void FmSynth::setAdsr(float attack, float decay, float sustain, float release) {
  adsr_ = {clampf(attack, 0.0f, 60.0f), clampf(decay, 0.0f, 60.0f), clampf(sustain, 0.0f, 1.0f),
           clampf(release, 0.0f, 60.0f)};
  adsrOn_ = true;
  rebuildVoice();
}

void FmSynth::clearAdsr() {
  adsrOn_ = false;
  rebuildVoice();
}

void FmSynth::setFilter(float cutoffHz, float resonance) {
  cutoffHz_ = cutoffHz;
  // PluginFx maps Cutoff 0..1 to 60 Hz .. 19 kHz with
  // hz = (exp(c * ln 20) - 1) / 19 * 18940 + 60, and treats exactly 1 as off.
  float c = 1.0f;
  if (cutoffHz < 19000.0f) {
    float hz = clampf(cutoffHz, 60.0f, 19000.0f);
    c = std::log(1.0f + 19.0f * (hz - 60.0f) / 18940.0f) / std::log(20.0f);
    if (c > 0.999f) c = 0.999f;
  }
  dx_->fx.Cutoff = c;
  dx_->fx.Reso = clampf(resonance, 0.0f, 1.0f);
}

void FmSynth::setBrightness(float amount) {
  brightness_ = clampf(amount, 0.0f, 1.0f);
  rebuildVoice();
}

void FmSynth::setVibrato(float rateHz, float depth) {
  lfoHz_ = rateHz;
  vibrato_ = clampf(depth, 0.0f, 1.0f);
  rebuildVoice();
}

void FmSynth::setTremolo(float rateHz, float depth) {
  lfoHz_ = rateHz;
  tremolo_ = clampf(depth, 0.0f, 1.0f);
  rebuildVoice();
}

void FmSynth::setGlide(float secondsPerOctave) {
  if (secondsPerOctave <= 0.0f) {
    dx_->setPortamentoMode(0, 0, 0);
    return;
  }
  // Porta::rates[i] glides 350 * 2^(-0.062 i) semitones per second.
  float semisPerSec = 12.0f / secondsPerOctave;
  int i = static_cast<int>(std::lround(-std::log2(semisPerSec / 350.0f) / 0.062f));
  i = i < 1 ? 1 : i > 127 ? 127 : i;  // 0 would read as "off"
  dx_->setPortamentoMode(127, 0, static_cast<uint8_t>(i));
}

void FmSynth::setAlgorithm(int algorithm) {
  algorithm_ = algorithm >= 1 && algorithm <= 32 ? algorithm : -1;
  rebuildVoice();
}

void FmSynth::setFeedback(int amount) {
  feedback_ = amount < 0 ? -1 : amount > 7 ? 7 : amount;
  rebuildVoice();
}

void FmSynth::setMono(bool on) { dx_->setMonoMode(on); }

void FmSynth::setTune(float semitones) {
  // Pitch is log2 Q24: 1 << 24 is an octave.
  dx_->controllers.masterTune = static_cast<int>(semitones * ((1 << 24) / 12.0f));
}

void FmSynth::applySettings() {
  dirty_ = false;
  uint8_t* d = dx_->data;
  std::memcpy(d, patch_, 155);
  if (algorithm_ > 0) d[kAlgorithm] = static_cast<uint8_t>(algorithm_ - 1);
  if (feedback_ >= 0) d[kFeedback] = static_cast<uint8_t>(feedback_);
  const uint8_t carriers = dx_->controllers.core->get_carrier_operators(d[kAlgorithm] & 31);

  for (int op = 0; op < 6; ++op) {
    uint8_t* o = d + op * kOpSize;
    const bool carrier = carriers & (1 << op);

    if (!carrier && brightness_ != 0.5f) {
      // Below 0.5 scale the modulator level toward 0; above, toward 99.
      float lvl = o[DEXED_OP_OUTPUT_LEV];
      lvl = brightness_ < 0.5f ? lvl * brightness_ * 2.0f
                               : lvl + (99.0f - lvl) * (brightness_ - 0.5f) * 2.0f;
      o[DEXED_OP_OUTPUT_LEV] = static_cast<uint8_t>(std::lround(lvl));
    }

    if (carrier && adsrOn_) {
      const int outlevel = Env::scaleoutlevel(o[DEXED_OP_OUTPUT_LEV]) << 5;
      const int sus = egLevelFor(adsr_.sustain, outlevel);
      const double top = envLevel(99, outlevel);
      const double susLvl = envLevel(sus, outlevel);
      const double floorLvl = top - kSilence;

      const int attack = riseRate(top, adsr_.attack);
      const int decay = fallRate(std::fmax(top - std::fmax(susLvl, floorLvl), kDb), adsr_.decay);
      const int release = fallRate(std::fmax(susLvl - floorLvl, kDb), adsr_.release);

      o[DEXED_OP_EG_R1] = attack;
      o[DEXED_OP_EG_R2] = decay;
      o[DEXED_OP_EG_R3] = decay;  // sustain edits while held glide at this rate
      o[DEXED_OP_EG_R4] = release;
      o[DEXED_OP_EG_L1] = 99;
      o[DEXED_OP_EG_L2] = sus;
      o[DEXED_OP_EG_L3] = sus;
      o[DEXED_OP_EG_L4] = 0;
      o[DEXED_OP_OSC_RATE_SCALE] = 0;  // same times on every key
    }

    if (carrier && tremolo_ >= 0.0f) o[DEXED_OP_AMP_MOD_SENS] = tremolo_ > 0.0f ? 3 : 0;
  }

  if (lfoHz_ >= 0.0f) {
    // Lfo::reset: speed s -> sr = s ? (165 s) >> 6 : 1, times 11 (more above
    // 160), and the LFO runs at sr * 25190424 / 2^32 Hz.
    int best = 0;
    float bestErr = 1e30f;
    for (int s = 0; s <= 99; ++s) {
      int sr = s == 0 ? 1 : (165 * s) >> 6;
      sr *= sr < 160 ? 11 : (11 + ((sr - 160) >> 4));
      float hz = sr * (25190424.0f / 4294967296.0f);
      float err = static_cast<float>(ratioErr(hz, lfoHz_));
      if (err < bestErr) bestErr = err, best = s;
    }
    d[kLfoSpeed] = static_cast<uint8_t>(best);
    d[kLfoDelay] = 0;
    d[kLfoWave] = kLfoSine;
  }
  if (vibrato_ >= 0.0f) {
    d[kLfoPitchDepth] = static_cast<uint8_t>(std::lround(vibrato_ * 99.0f));
    d[kLfoPitchSens] = 3;  // depth 99 -> about +/-1.5 semitones
  }
  if (tremolo_ >= 0.0f) d[kLfoAmpDepth] = static_cast<uint8_t>(std::lround(tremolo_ * 99.0f));

  dx_->doRefreshVoice();
}

void FmSynth::render(int16_t* out, size_t n) {
  if (dirty_) applySettings();
  dx_->getSamples(static_cast<uint16_t>(n), out);
  // Frees voices whose carriers have gone silent. Dexed does this only here;
  // MicroDexed's sketch polled it from loop(). Without it every voice that
  // ever played stays live and is rendered (silently) forever.
  playing_ = dx_->getNumNotesPlaying();
}
