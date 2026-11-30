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
  uint8_t notesPlaying();

  // n must be a multiple of 64 (the core renders in 64-sample chunks).
  void render(int16_t* out, size_t n);

 private:
  Dexed* dx_;
};
