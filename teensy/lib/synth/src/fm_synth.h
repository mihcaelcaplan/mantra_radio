// FmSynth: the MicroDexed DX7 FM engine behind a small, hardware-free API.
//
// Plain C++: no Arduino, no Teensy Audio library. Mono output, 16-bit.
// Not thread-safe: call everything from the audio context. MIDI from other
// contexts goes through midi::EventQueue and is applied with handle() at the
// start of each block (see SynthSource in synth_source.h).
#pragma once

#include <cstddef>
#include <cstdint>

class Dexed;

class FmSynth {
 public:
  explicit FmSynth(uint32_t sampleRate = 44100);
  ~FmSynth();
  FmSynth(const FmSynth&) = delete;
  FmSynth& operator=(const FmSynth&) = delete;

  void noteOn(uint8_t note, uint8_t velocity);  // velocity 0 = note off
  void noteOff(uint8_t note);
  void controlChange(uint8_t cc, uint8_t value);
  void pitchBend(int16_t value);    // -8192..8191
  void aftertouch(uint8_t pressure);
  void allNotesOff();               // release all voices
  void panic();                     // silence immediately

  // Voice data. DX7 single voice: 155 unpacked bytes (VCED) or 128 packed
  // bytes (one entry of a 32-voice bulk dump).
  bool loadVoice(const uint8_t vced[155]);
  bool loadPackedVoice(const uint8_t packed[128]);

  void setVolume(float v);          // 0..1.27, MicroDexed's "sound intensity"
  void setPolyphony(uint8_t n);
  uint8_t notesPlaying();  // as of the last render()

  // ---- Sound shaping. Each setting sits on top of the loaded voice and
  // survives loadVoice(). Changes reach notes that are already playing.

  // Amplitude envelope, applied to the carrier operators (the ones you hear).
  // The modulators keep the voice's own envelopes, so the timbre still moves.
  //   attack   seconds from silence to full level
  //   decay    seconds from full level down to the sustain level
  //   sustain  level while the key is held, 0..1 (amplitude)
  //   release  seconds to fade out after the key is let go
  // Times are approximate (the DX7 has 100 rate steps, about 20% apart).
  // Decay and release count to -60 dB, where the note is inaudible.
  void setAdsr(float attack, float decay, float sustain, float release);
  void clearAdsr();  // back to the voice's own envelopes

  // 24 dB/octave low-pass with resonance 0..1. 19 kHz and above turns it off.
  void setFilter(float cutoffHz, float resonance = 0.0f);

  // FM brightness: scales the modulator levels. 0 = pure sine carriers,
  // 0.5 = the voice as programmed, 1 = modulators at full level.
  void setBrightness(float amount);

  // Vibrato (pitch) and tremolo (volume). depth 0..1; 0 turns it off.
  // Vibrato depth 1 is about +/-1.5 semitones; tremolo depth 1 is full.
  // There is one LFO, so they share a rate: the last call sets it.
  void setVibrato(float rateHz, float depth);
  void setTremolo(float rateHz, float depth);

  // Portamento: seconds to glide one octave. 0 = off.
  void setGlide(float secondsPerOctave);

  // DX7 algorithm 1..32 (the operator routing), and operator feedback 0..7.
  // Anything out of range (e.g. -1) goes back to the voice's own.
  void setAlgorithm(int algorithm);
  void setFeedback(int amount);

  // Mono: one voice, legato. Off = polyphonic.
  void setMono(bool on);

  // Pitch offset in semitones, fractions allowed (0.5 = a quarter tone).
  void setTune(float semitones);

  // n must be a multiple of 64 (the core renders in 64-sample chunks).
  void render(int16_t* out, size_t n);

 private:
  struct Adsr {
    float attack, decay, sustain, release;
  };
  void rebuildVoice() { dirty_ = true; }  // done once, at the next render()
  void applySettings();  // patch_ + settings -> dx_->data, then refresh voices
  void adsrCC(uint8_t cc, uint8_t value);

  Dexed* dx_;
  uint8_t patch_[156];  // the voice as loaded, before the settings below
  bool dirty_ = false;
  uint8_t playing_ = 0;

  bool adsrOn_ = false;
  Adsr adsr_{0.005f, 0.3f, 0.8f, 0.3f};  // also the start point for CC control
  float brightness_ = 0.5f;
  float lfoHz_ = -1.0f;  // < 0: the voice's own LFO
  float vibrato_ = -1.0f;
  float tremolo_ = -1.0f;
  float cutoffHz_ = 20000.0f;
  int algorithm_ = -1;  // 1..32, or -1: the voice's own
  int feedback_ = -1;   // 0..7, or -1: the voice's own
};
