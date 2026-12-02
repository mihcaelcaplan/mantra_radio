// teensy_live: the Teensy's engine and synth, live on a Mac. macOS only.
//
// The same engine and SynthSource as the board, with the hardware swapped:
//   I2S interrupt -> CoreAudio output callback, which calls Engine::render()
//                    in 128-frame blocks, as AudioEngineNode::update() does
//   usbMIDI       -> CoreMIDI: every MIDI source on the Mac, posted into
//                    SynthSource from the main thread, as the board's loop()
//                    posts usbMIDI
//
// Two ways to run it:
//
//   teensy_live                    the synth window (synth_window.h): keys
//                                  and sliders straight into SynthSource,
//                                  no ESP32 and no bridge
//   teensy_live --bridge PATH      no window: the Teensy end of the bridge on
//                                  a Unix socket, running the real dispatcher
//                                  (lib/bridge_slave) in its loop(). Start
//                                  esp32_live (esp32/host) against it; its
//                                  window then plays this synth over the
//                                  bridge. A MIDI keyboard still plays it
//                                  directly, as USB MIDI would.
//
//   make -C teensy/host live       (the window)
//   make -C esp32/host live        (both ends, over the bridge)
#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/CoreMIDI.h>
#include <dispatch/dispatch.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "bridge_slave.h"
#include "engine.h"
#include "event_queue.h"
#include "midi_event.h"
#include "socket_transport.h"
#include "synth_source.h"
#include "synth_window.h"

namespace {

Engine engine;
SynthSource* synth = nullptr;  // heap: ~380 KB of effect buffers
AudioUnit audioUnit = nullptr;
bool bridged = false;              // --bridge: the dispatcher owns gain
std::atomic<float> volume{0.5f};   // the window's volume (the stub codec's volume())
std::mutex audioMutex;             // AudioNoInterrupts(), on host: held by render() and engine setters

// ---- Audio out: the I2S side.

struct Out {
  int16_t l[Engine::kBlock], r[Engine::kBlock];
  size_t pos = Engine::kBlock;  // frames of the current block already played
} out;

// CoreAudio thread. Plays the engine's 128-frame blocks, rendering a new one
// whenever the last is used up, so render() sees exactly the board's blocks
// whatever buffer size CoreAudio asks for.
OSStatus renderCallback(void*, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32 frames,
                        AudioBufferList* io) {
  auto* dst = static_cast<int16_t*>(io->mBuffers[0].mData);
  for (UInt32 i = 0; i < frames; ++i) {
    if (out.pos == Engine::kBlock) {
      std::lock_guard<std::mutex> lock(audioMutex);
      if (!bridged) engine.setGain(volume.load(std::memory_order_relaxed));
      engine.render(out.l, out.r);
      out.pos = 0;
    }
    dst[2 * i] = out.l[out.pos];
    dst[2 * i + 1] = out.r[out.pos];
    ++out.pos;
  }
  return noErr;
}

AudioUnit startAudio() {
  AudioComponentDescription desc{};
  desc.componentType = kAudioUnitType_Output;
  desc.componentSubType = kAudioUnitSubType_DefaultOutput;
  desc.componentManufacturer = kAudioUnitManufacturer_Apple;
  AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
  AudioUnit unit = nullptr;
  if (!comp || AudioComponentInstanceNew(comp, &unit) != noErr) return nullptr;

  // What the codec gets: s16 stereo interleaved at 44.1 kHz. CoreAudio
  // converts to the device's own format and rate.
  AudioStreamBasicDescription fmt{};
  fmt.mSampleRate = Engine::kSampleRate;
  fmt.mFormatID = kAudioFormatLinearPCM;
  fmt.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
  fmt.mChannelsPerFrame = 2;
  fmt.mBitsPerChannel = 16;
  fmt.mBytesPerFrame = 4;
  fmt.mFramesPerPacket = 1;
  fmt.mBytesPerPacket = 4;
  AURenderCallbackStruct cb{renderCallback, nullptr};
  if (AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &fmt, sizeof fmt) ||
      AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb) ||
      AudioUnitInitialize(unit) || AudioOutputUnitStart(unit)) {
    AudioComponentInstanceDispose(unit);
    return nullptr;
  }
  return unit;
}

// Main thread only: the one producer SynthSource's queue allows.
bool post(const midi::Event& e) {
  if (synth->post(e)) return true;
  std::fprintf(stderr, "synth queue full, event dropped\n");
  return false;
}

// ---- MIDI in. CoreMIDI calls back on its own thread, so events hop
// through this queue and are posted on the main thread: by a dispatch to
// the main queue under the window, by the loop with --bridge.

midi::EventQueue<256> coreMidiQueue;
MIDIPortRef midiPort = 0;
std::atomic<bool> midiSetupChanged{false};

void drainMidi() {
  midi::Event e;
  while (coreMidiQueue.pop(e)) post(e);
}

void onMidi(const MIDIEventList* list) {
  const MIDIEventPacket* p = &list->packet[0];
  for (UInt32 i = 0; i < list->numPackets; ++i) {
    for (UInt32 w = 0; w < p->wordCount; ++w) {
      const uint32_t word = p->words[w];
      if ((word >> 28) != 0x2) continue;  // UMP type 2: MIDI 1.0 channel voice
      const uint8_t status = (word >> 16) & 0xFF;
      coreMidiQueue.push(midi::Event{static_cast<midi::Type>(status & 0xF0), static_cast<uint8_t>(status & 0x0F),
                                     static_cast<uint8_t>((word >> 8) & 0x7F), static_cast<uint8_t>(word & 0x7F),
                                     midi::Source::Usb});
    }
    p = MIDIEventPacketNext(p);
  }
  if (!bridged) dispatch_async(dispatch_get_main_queue(), ^{ drainMidi(); });
}

// Listens to every MIDI source. Rerun when devices come and go.
void connectMidiSources() {
  const ItemCount n = MIDIGetNumberOfSources();
  for (ItemCount i = 0; i < n; ++i) {
    MIDIEndpointRef src = MIDIGetSource(i);
    MIDIPortDisconnectSource(midiPort, src);  // no double connections
    MIDIPortConnectSource(midiPort, src, nullptr);
    CFStringRef name = nullptr;
    char buf[128] = "?";
    if (MIDIObjectGetStringProperty(src, kMIDIPropertyDisplayName, &name) == noErr && name) {
      CFStringGetCString(name, buf, sizeof buf, kCFStringEncodingUTF8);
      CFRelease(name);
    }
    std::fprintf(stderr, "midi in: %s\n", buf);
  }
  if (n == 0) std::fprintf(stderr, "midi in: no devices (plug one in any time)\n");
}

// Notifications arrive on the main thread's run loop (the window runs it;
// the --bridge loop gives it a turn now and then).
bool startMidi() {
  MIDIClientRef client = 0;
  OSStatus err = MIDIClientCreateWithBlock(CFSTR("teensy_live"), &client, ^(const MIDINotification* n) {
    if (n->messageID == kMIDIMsgSetupChanged) midiSetupChanged = true;
  });
  if (err != noErr) return false;
  if (MIDIInputPortCreateWithProtocol(client, CFSTR("in"), kMIDIProtocol_1_0, &midiPort,
                                      ^(const MIDIEventList* list, void*) { onMidi(list); }) != noErr)
    return false;
  connectMidiSources();
  return true;
}

[[noreturn]] void quitNow(const char* extra = nullptr) {
  if (audioUnit) {
    AudioOutputUnitStop(audioUnit);
    AudioComponentInstanceDispose(audioUnit);
  }
  std::fprintf(stderr, "blocks %u  underruns %u  midi dropped %u\n", engine.stats().blocks,
               engine.stats().underruns, coreMidiQueue.dropped());
  if (extra) std::fprintf(stderr, "%s\n", extra);
  std::exit(0);
}

// ---- Window mode: the window plays SynthSource directly.

class DirectBackend : public SynthWindowBackend {
 public:
  bool note(const midi::Event& e) override { return post(e); }
  bool setting(uint8_t type, const bridge::msg::Param& p) override {
    if (type == bridge::msg::kEngineGain) {
      volume.store(p.v[0]);
      return true;
    }
    // The dispatcher's own translation, so the bridge path sets the same.
    return applyParam(*synth, type, p) != ParamResult::Busy;
  }
  [[noreturn]] void quit() override { quitNow(); }
};

// ---- Bridge mode: the board's loop(), with the dispatcher.

class LivePlatform : public BridgePlatform {
 public:
  void lockAudio() override { audioMutex.lock(); }
  void unlockAudio() override { audioMutex.unlock(); }
  uint32_t millis() override {
    return static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start_).count());
  }

 private:
  std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};

volatile std::sig_atomic_t gStop = 0;
void onSignal(int) { gStop = 1; }

[[noreturn]] void runBridge(const char* path, bool useMidi) {
  static bridge::SocketSlave socket;
  static LivePlatform platform;
  static BridgeSlave slave(socket, engine, *synth, platform, "teensy_live");
  std::signal(SIGPIPE, SIG_IGN);
  std::signal(SIGINT, onSignal);
  std::signal(SIGTERM, onSignal);
  if (!socket.listen(path)) {
    std::fprintf(stderr, "can't listen on %s\n", path);
    std::exit(1);
  }
  slave.begin();
  if (useMidi && !startMidi()) std::fprintf(stderr, "CoreMIDI unavailable\n");
  std::fprintf(stderr, "teensy_live: bridge on %s; start esp32_live (Ctrl-C quits)\n", path);

  bool wasConnected = false;
  auto lastRunLoop = std::chrono::steady_clock::now();
  while (!gStop) {
    // loop(): the dispatcher, then USB MIDI, as on the board.
    const bool busy = slave.service();
    drainMidi();
    if (socket.connected() != wasConnected) {
      wasConnected = socket.connected();
      std::fprintf(stderr, "teensy_live: esp32 %s\n", wasConnected ? "connected" : "disconnected");
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - lastRunLoop > std::chrono::milliseconds(50)) {  // CoreMIDI hot-plug notifications
      lastRunLoop = now;
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, true);
      if (midiSetupChanged.exchange(false)) connectMidiSources();
    }
    if (!busy) std::this_thread::sleep_for(std::chrono::microseconds(100));
  }

  const BridgeSlave::Stats& b = slave.stats();
  char line[256];
  std::snprintf(line, sizeof line,
                "bridge: transfers %u  bad %u  lost %u  handshakes %u  batches %u (dup %u)  midi %u  busy %u  "
                "bad msgs %u",
                b.transfers, b.badFrames, b.lostFrames, b.handshakes, b.batches, b.duplicates, b.midiEvents, b.busy,
                b.badMessages);
  quitNow(line);
}

void usage() {
  std::fprintf(stderr,
               "usage: teensy_live [options]\n"
               "  --bridge PATH  no window: be the Teensy end of the bridge on a Unix\n"
               "                 socket, for esp32_live (esp32/host)\n"
               "  --volume V     starting volume 0..1 (default 0.5; with --bridge, until\n"
               "                 the ESP32 sends its own)\n"
               "  --no-midi      don't open CoreMIDI\n");
}

}  // namespace

int main(int argc, char** argv) {
  float startVolume = 0.5f;
  bool useMidi = true;
  const char* bridgePath = nullptr;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--volume" && i + 1 < argc) startVolume = static_cast<float>(std::atof(argv[++i]));
    else if (a == "--bridge" && i + 1 < argc) bridgePath = argv[++i];
    else if (a == "--no-midi") useMidi = false;
    else {
      usage();
      return a == "-h" || a == "--help" ? 0 : 2;
    }
  }
  if (bridgePath && std::strlen(bridgePath) > bridge::kMaxSocketPath) {
    std::fprintf(stderr, "socket path too long (max %zu bytes)\n", bridge::kMaxSocketPath);
    return 2;
  }

  synth = new SynthSource();
  if (!synth->effectsOk()) std::fprintf(stderr, "ERROR: effects off, out of memory\n");
  engine.setSynth(synth);
  engine.setSource(Engine::Source::Synth);  // as the board's setup()
  bridged = bridgePath != nullptr;
  volume = startVolume;
  if (bridged) engine.setGain(startVolume);  // until the ESP32 sends engine.gain

  audioUnit = startAudio();
  if (!audioUnit) {
    std::fprintf(stderr, "can't open the default audio output\n");
    return 1;
  }

  if (bridged) runBridge(bridgePath, useMidi);

  if (useMidi && !startMidi()) std::fprintf(stderr, "CoreMIDI unavailable; keyboard only\n");
  // Hot-plug: notifications come on the main run loop, which the window runs.
  static dispatch_source_t hotplug = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
  dispatch_source_set_timer(hotplug, DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC);
  dispatch_source_set_event_handler(hotplug, ^{
    if (midiSetupChanged.exchange(false)) connectMidiSources();
  });
  dispatch_resume(hotplug);

  static DirectBackend backend;
  std::fprintf(stderr, "teensy_live: play in the window; Esc, Cmd-Q or close quits\n");
  SynthWindowOptions o;
  o.title = "teensy_live: Teensy synth, direct";
  o.volume = startVolume;
  runSynthWindow(backend, o);
}
