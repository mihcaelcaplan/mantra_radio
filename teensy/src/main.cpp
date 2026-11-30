// Teensy 4.1 + Audio Shield: runs the audio engine (lib/engine) and sends
// its output to the SGTL5000 over I2S.
//
// This file is the only hardware layer: an AudioStream node that calls
// Engine::render() from the audio interrupt, plus codec setup. All audio
// logic lives in lib/engine and also runs on host (see host/).
//
// Serial commands (115200 baud):
//   f  synth source     t  tone source     s  stream source (bridge fifo)
//   0  silence          +  volume up       -  volume down     ?  stats
//
// USB MIDI (USB type Serial + MIDI + Audio) plays the synth.
#include <Arduino.h>
#include <Audio.h>

#include "engine.h"
#include "midi_event.h"
#include "synth_source.h"

static_assert(Engine::kBlock == AUDIO_BLOCK_SAMPLES, "engine block size must match Audio library");

class AudioEngineNode : public AudioStream {
 public:
  explicit AudioEngineNode(Engine& engine) : AudioStream(0, nullptr), engine_(engine) {}

  void update() override {
    audio_block_t* l = allocate();
    audio_block_t* r = allocate();
    if (!l || !r) {
      if (l) release(l);
      if (r) release(r);
      return;
    }
    engine_.render(l->data, r->data);
    transmit(l, 0);
    transmit(r, 1);
    release(l);
    release(r);
  }

 private:
  Engine& engine_;
};

static Engine engine;
static SynthSource synth;  // MicroDexed FM synth, Engine::Source::Synth
static AudioEngineNode engineNode(engine);
static AudioOutputI2S i2sOut;
static AudioConnection patchL(engineNode, 0, i2sOut, 0);
static AudioConnection patchR(engineNode, 1, i2sOut, 1);
static AudioControlSGTL5000 codec;

static float volume = 0.5f;

static const char* sourceName(Engine::Source s) {
  switch (s) {
    case Engine::Source::Tone: return "tone";
    case Engine::Source::Synth: return "synth";
    case Engine::Source::Stream: return "stream";
    default: return "silence";
  }
}

static void setSource(Engine::Source s) {
  AudioNoInterrupts();
  engine.setSource(s);
  AudioInterrupts();
  Serial.printf("source: %s\n", sourceName(s));
}

static void setVolume(float v) {
  volume = constrain(v, 0.0f, 1.0f);
  codec.volume(volume);
  Serial.printf("volume: %.2f\n", volume);
}

static void printStats() {
  AudioNoInterrupts();
  Engine::Stats st = engine.stats();
  size_t fill = engine.fifo().size();
  bool buffering = engine.buffering();
  AudioInterrupts();
  Serial.printf("source %s  fifo %u%s  underruns %lu  dropped %lu  repeated %lu  cpu %.2f%%  mem %u\n",
                sourceName(engine.source()), (unsigned)fill, buffering ? " (buffering)" : "",
                (unsigned long)st.underruns, (unsigned long)st.dropped, (unsigned long)st.repeated,
                AudioProcessorUsageMax(), AudioMemoryUsageMax());
}

void setup() {
  Serial.begin(115200);
  AudioMemory(8);
  codec.enable();
  setVolume(volume);
  engine.setToneFrequency(440.0f);
  engine.setToneAmplitude(0.5f);
  engine.setSynth(&synth);
  setSource(Engine::Source::Synth);
  Serial.println("mantra radio audio engine");
}

void loop() {
  while (Serial.available()) {
    switch (Serial.read()) {
      case 't': setSource(Engine::Source::Tone); break;
      case 'f': setSource(Engine::Source::Synth); break;
      case 's': setSource(Engine::Source::Stream); break;
      case '0': setSource(Engine::Source::Silence); break;
      case '+': setVolume(volume + 0.05f); break;
      case '-': setVolume(volume - 0.05f); break;
      case '?': printStats(); break;
      default: break;
    }
  }

  // USB MIDI -> synth queue. usbMIDI types use the MIDI status values
  // (0x80 NoteOff ... 0xE0 PitchBend) and channels 1..16.
  while (usbMIDI.read()) {
    uint8_t type = usbMIDI.getType();
    if (type < 0x80 || type >= 0xF0) continue;  // sysex, clock, etc.
    midi::Event e{static_cast<midi::Type>(type), static_cast<uint8_t>(usbMIDI.getChannel() - 1),
                  usbMIDI.getData1(), usbMIDI.getData2(), midi::Source::Usb};
    synth.post(e);
  }

  // TODO(bridge): feed MIDI bytes from the ESP32 through a midi::Parser
  // (Source::Bridge) and synth.post() the events, like USB above.
  // TODO(bridge): pull frames from the ESP32 over SPI and
  // engine.fifo().push() them here.
}
