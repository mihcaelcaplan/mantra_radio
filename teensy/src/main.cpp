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
//   m  next SPI mode for the bridge (0-3), for bench bring-up
//
// USB MIDI (USB type Serial + MIDI + Audio) plays the synth.
//
// The ESP32 bridge (docs/bridge.md): SPI1 slave in spi_slave.cpp, and the
// dispatcher in lib/bridge_slave, run from loop(). `?` also prints its
// counters.
//
// The ESP32 can also update this firmware (fw.* messages, its /update page):
// the image goes to a flash buffer (src/fw_flash.cpp), is checked, copied
// over the program, and the Teensy resets. Audio is silenced meanwhile.
//
// Build with -D MANTRA_METER (`pio run -e teensy41_meter`) to print, once a
// second, the cycles each render() takes (min/avg/max, and % of the block's
// time) and the free heap. Build with -D MANTRA_LINKTEST
// (`pio run -e teensy41_linktest`) to print the bridge link test's counters
// once a second while the ESP32 runs it. -D MANTRA_SPI_MODE=n sets the
// starting SPI mode.
//
// About 2 s after boot, once USB serial is up, one `boot:` line sums up the
// numbers a first bench session needs.
#include <Arduino.h>
#include <Audio.h>
#include <malloc.h>

#include "bridge_slave.h"
#include "engine.h"
#include "fw_flash.h"
#include "midi_event.h"
#include "spi_slave.h"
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
#ifdef MANTRA_METER
    const uint32_t t0 = ARM_DWT_CYCCNT;
    engine_.render(l->data, r->data);
    const uint32_t cycles = ARM_DWT_CYCCNT - t0;
    if (cycles < meter.min) meter.min = cycles;
    if (cycles > meter.max) meter.max = cycles;
    meter.sum += cycles;
    meter.count++;
#else
    engine_.render(l->data, r->data);
#endif
    transmit(l, 0);
    transmit(r, 1);
    release(l);
    release(r);
  }

#ifdef MANTRA_METER
  // Cycles per render(), since the last reset. Read and reset with audio
  // interrupts off.
  struct Meter {
    uint32_t min = UINT32_MAX;
    uint32_t max = 0;
    uint64_t sum = 0;
    uint32_t count = 0;
  } meter;
#endif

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

// What the bridge dispatcher needs from the board.
class BoardPlatform : public BridgePlatform {
 public:
  void lockAudio() override { AudioNoInterrupts(); }
  void unlockAudio() override { AudioInterrupts(); }
  uint32_t millis() override { return ::millis(); }
  float cpuPercent() override { return AudioProcessorUsageMax(); }
};

static SpiSlaveTransport spiLink;
static BoardPlatform platform;
static BridgeSlave bridgeSlave(spiLink, engine, synth, platform, "teensy41");
static FlashFirmwareStore fwStore;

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

// Free heap (RAM2): the untouched space above the heap top, plus freed
// blocks malloc can reuse. The effects allocate about 383 KB at startup.
extern "C" char* __brkval;
extern unsigned long _heap_end;
static size_t freeHeap() {
  return static_cast<size_t>(reinterpret_cast<char*>(&_heap_end) - __brkval) + mallinfo().fordblks;
}

#ifdef MANTRA_METER
static void printMeter() {
  AudioNoInterrupts();
  AudioEngineNode::Meter m = engineNode.meter;
  engineNode.meter = AudioEngineNode::Meter{};
  AudioInterrupts();
  if (m.count == 0) {
    Serial.println("meter: no blocks rendered");
    return;
  }
  const float usPerCycle = 1e6f / F_CPU_ACTUAL;
  const float budgetUs = AUDIO_BLOCK_SAMPLES * 1e6f / AUDIO_SAMPLE_RATE_EXACT;
  const float avgUs = static_cast<float>(m.sum) / m.count * usPerCycle;
  const float maxUs = m.max * usPerCycle;
  Serial.printf("meter: render min %.1f avg %.1f max %.1f us = avg %.1f%% max %.1f%% of %.0f us  (%lu blocks)  heap free %u\n",
                m.min * usPerCycle, avgUs, maxUs, 100.0f * avgUs / budgetUs, 100.0f * maxUs / budgetUs,
                budgetUs, (unsigned long)m.count, (unsigned)freeHeap());
}
#endif

static void printLinkTest();

static void printStats() {
  AudioNoInterrupts();
  Engine::Stats st = engine.stats();
  size_t fill = engine.fifo().size();
  bool buffering = engine.buffering();
  AudioInterrupts();
  Serial.printf("source %s  fifo %u%s  underruns %lu  dropped %lu  repeated %lu  cpu %.2f%%  mem %u  heap free %u%s\n",
                sourceName(engine.source()), (unsigned)fill, buffering ? " (buffering)" : "",
                (unsigned long)st.underruns, (unsigned long)st.dropped, (unsigned long)st.repeated,
                AudioProcessorUsageMax(), AudioMemoryUsageMax(), (unsigned)freeHeap(),
                synth.effectsOk() ? "" : "  EFFECTS OFF: out of memory");
  const BridgeSlave::Stats& b = bridgeSlave.stats();
  const SpiSlaveTransport::Stats& t = spiLink.stats();
  Serial.printf("bridge %s  transfers %lu (short %lu)  bad %lu  lost %lu  batches %lu (dup %lu)  resets %lu  "
                "audio %lu (fifo full %lu)  midi %lu  busy %lu  bad msgs %lu  backstops %lu  strays %lu\n",
                bridgeSlave.linked() ? "linked" : "waiting", (unsigned long)t.transfers, (unsigned long)t.short_,
                (unsigned long)b.badFrames, (unsigned long)b.lostFrames, (unsigned long)b.batches,
                (unsigned long)b.duplicates, (unsigned long)b.resets, (unsigned long)b.audioFrames,
                (unsigned long)b.audioDropped, (unsigned long)b.midiEvents, (unsigned long)b.busy,
                (unsigned long)b.badMessages, (unsigned long)t.backstops, (unsigned long)t.strays);
  const bridge::msg::FwStatus& fw = bridgeSlave.firmwareStatus();
  if (fw.state != bridge::msg::kFwIdle)
    Serial.printf("firmware update: state %u (%s)  %lu of %lu bytes\n", fw.state, bridge::msg::fwErrorText(fw.error),
                  (unsigned long)fw.written, (unsigned long)fw.size);
  const bridge::msg::LinkTestCounters& k = bridgeSlave.linkTest();
  if (bridgeSlave.linkTestActive() || k.ok || k.crcErrors || k.patternErrors) printLinkTest();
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
  spiLink.begin();
  bridgeSlave.setFirmwareStore(&fwStore);
  bridgeSlave.begin();  // READY up: the first reply carries link.hello
  Serial.println("mantra radio audio engine");
#ifdef MANTRA_METER
  ARM_DEMCR |= ARM_DEMCR_TRCENA;  // cycle counter (startup enables it; be sure)
  ARM_DWT_CTRL |= ARM_DWT_CTRL_CYCCNTENA;
#endif
}

static void printLinkTest() {
  const bridge::msg::LinkTestCounters& k = bridgeSlave.linkTest();
  const SpiSlaveTransport::Stats& t = spiLink.stats();
  Serial.printf("linktest %s: ok %lu  crc %lu  pattern %lu  missed %lu  dup %lu  last %lu  |  spi mode %u  "
                "transfers %lu (short %lu)  backstops %lu  strays %lu\n",
                bridgeSlave.linkTestActive() ? "running" : "stopped", (unsigned long)k.ok,
                (unsigned long)k.crcErrors, (unsigned long)k.patternErrors, (unsigned long)k.missed,
                (unsigned long)k.duplicates, (unsigned long)k.lastCounter, spiLink.mode(),
                (unsigned long)t.transfers, (unsigned long)t.short_, (unsigned long)t.backstops,
                (unsigned long)t.strays);
}

static void nextSpiMode() {
  const uint8_t m = (spiLink.mode() + 1) & 3;
  if (spiLink.setMode(m))
    Serial.printf("spi mode %u (CPOL %u, CPHA %u); set the ESP32 to match\n", m, m >> 1, m & 1);
  else
    Serial.println("spi mode unchanged: a transfer was in progress, try again");
}

// One line, ~2 s after boot once USB serial is up: what a first bench
// session needs. The effects allocate their buffers when `synth` is
// constructed, before setup() and before serial is up; if that failed they
// stay off (the synth still plays), and this says so loudly.
static void bootSummary() {
  static bool done = false;
  if (done || !Serial || millis() < 2000) return;
  done = true;
  Serial.printf("boot: cpu %.1f%% of a %.0f us block (max), audio blocks %u, heap free %u, effects %s, "
                "spi mode %u, bridge %s\n",
                AudioProcessorUsageMax(), AUDIO_BLOCK_SAMPLES * 1e6f / AUDIO_SAMPLE_RATE_EXACT,
                AudioMemoryUsageMax(), (unsigned)freeHeap(), synth.effectsOk() ? "ok" : "OFF",
                spiLink.mode(), bridgeSlave.linked() ? "linked" : "waiting");
  if (!synth.effectsOk())
    Serial.printf("ERROR: effects off, their buffers didn't fit in the heap (%u B free)\n", (unsigned)freeHeap());
}

void loop() {
  // The bridge first: loop() must come round once per 2.9 ms audio block
  // while streaming, and nothing on this path blocks or prints.
  bridgeSlave.service();
  bootSummary();
#ifdef MANTRA_LINKTEST
  static elapsedMillis sinceLinkTest;
  if (sinceLinkTest >= 1000) {
    sinceLinkTest = 0;
    if (bridgeSlave.linkTestActive()) printLinkTest();
  }
#endif
#ifdef MANTRA_METER
  static elapsedMillis sinceMeter;
  if (sinceMeter >= 1000) {
    sinceMeter = 0;
    printMeter();
  }
#endif

  while (Serial.available()) {
    switch (Serial.read()) {
      case 't': setSource(Engine::Source::Tone); break;
      case 'f': setSource(Engine::Source::Synth); break;
      case 's': setSource(Engine::Source::Stream); break;
      case '0': setSource(Engine::Source::Silence); break;
      case '+': setVolume(volume + 0.05f); break;
      case '-': setVolume(volume - 0.05f); break;
      case '?': printStats(); break;
      case 'm': nextSpiMode(); break;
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

  // MIDI and audio from the ESP32 arrive through bridgeSlave.service() above:
  // midi.event -> synth.post() (Source::Bridge), audio.frames -> engine.fifo().
}
