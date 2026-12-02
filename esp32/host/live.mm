// esp32_live: the ESP32 end of the bridge with the synth window, so the
// Teensy synth can be played live through the whole link. macOS only.
//
//   window (synth_window.h) -> bridge::Master -> Unix socket -> teensy_live --bridge
//     keys:    Master::sendMidi()  -> midi.event
//     sliders: Master::set()       -> synth.param, fx.param, engine.gain
//
// The same Master as the firmware (esp32/src/bridge_task.cpp), on its own
// thread as on the board's bridge task; the window's thread is the single
// producer for both of its queues, as httpd is on the board. No audio
// stream: the Teensy plays its synth (this sets engine.source synth).
//
//   make -C esp32/host live          builds both, starts teensy_live --bridge, then this
//   teensy/host/build/teensy_live --bridge /tmp/mr.sock &
//   esp32/host/build/esp32_live --sock /tmp/mr.sock
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "bridge/master.h"
#include "bridge/protocol.h"
#include "socket_transport.h"
#include "synth_window.h"

namespace {

namespace msg = bridge::msg;

std::string sockPath = "/tmp/mantra_live.sock";
bridge::SocketMaster link;
bridge::Master* master = nullptr;
std::atomic<bool> connected{false};

void logLine(const char* line, void*) { std::fprintf(stderr, "esp32_live: %s\n", line); }

// The board's bridge task: connect, then poll() forever.
void bridgeTask() {
  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  bool announcedWait = false;
  for (;;) {
    if (!link.connected()) {
      connected = false;
      if (!link.connect(sockPath.c_str(), 500)) {
        if (!announcedWait) std::fprintf(stderr, "esp32_live: waiting for teensy_live --bridge %s\n", sockPath.c_str());
        announcedWait = true;
        continue;
      }
      announcedWait = false;
      connected = true;
      std::fprintf(stderr, "esp32_live: connected to %s\n", sockPath.c_str());
    }
    const double now = std::chrono::duration<double>(clock::now() - t0).count();
    const bridge::Master::Result r = master->poll(now);
    if (r == bridge::Master::Result::Failed && !link.connected()) {
      std::fprintf(stderr, "esp32_live: link lost, reconnecting\n");
      master->linkLost();
      continue;
    }
    if (r == bridge::Master::Result::Idle) std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
}

class BridgeBackend : public SynthWindowBackend {
 public:
  bool note(const midi::Event& e) override {
    bridge::Master::Midi m;
    m.type = static_cast<uint8_t>(e.type);
    m.channel = e.channel;
    m.data1 = e.data1;
    m.data2 = e.data2;
    return master->sendMidi(m);
  }
  bool setting(uint8_t type, const msg::Param& p) override {
    bridge::Master::Setting s;
    s.type = type;
    s.p = p;
    return master->set(s);
  }
  // Read from the window's thread while the bridge thread runs Master:
  // approximate, display only (as master.h allows for its counters).
  std::string status() override {
    char line[200];
    if (!connected) {
      std::snprintf(line, sizeof line, "bridge: waiting for teensy_live --bridge %s", sockPath.c_str());
    } else if (master->versionMismatch()) {
      std::snprintf(line, sizeof line, "bridge: VERSION MISMATCH with the Teensy side; rebuild both");
    } else if (!master->linked()) {
      std::snprintf(line, sizeof line, "bridge: connected, handshaking...");
    } else {
      const bridge::Master::Stats& s = master->stats();
      std::snprintf(line, sizeof line,
                    "bridge: linked to \"%s\"   transfers %u   settings acked %u   midi acked %u (dropped %u)",
                    master->peer().build, s.transfers, master->settingsAcked(), master->midiAcked(),
                    master->midiDropped());
    }
    return line;
  }
  [[noreturn]] void quit() override {
    const bridge::Master::Stats& s = master->stats();
    std::fprintf(stderr,
                 "esp32_live: transfers %u, timeouts %u, bad replies %u, batches acked %u, settings acked %u, "
                 "midi acked %u, midi dropped %u, peer resets %u\n",
                 s.transfers, s.timeouts, s.badReplies, s.batchesAcked, master->settingsAcked(), master->midiAcked(),
                 master->midiDropped(), s.peerResets);
    std::exit(0);
  }
};

void usage() {
  std::fprintf(stderr,
               "usage: esp32_live [--sock PATH] [--volume V]\n"
               "  --sock PATH  teensy_live --bridge's socket (default /tmp/mantra_live.sock)\n"
               "  --volume V   starting volume 0..1 (default 0.5)\n");
}

}  // namespace

int main(int argc, char** argv) {
  float volume = 0.5f;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--sock" && i + 1 < argc) sockPath = argv[++i];
    else if (a == "--volume" && i + 1 < argc) volume = static_cast<float>(std::atof(argv[++i]));
    else {
      usage();
      return a == "-h" || a == "--help" ? 0 : 2;
    }
  }
  if (sockPath.size() > bridge::kMaxSocketPath) {
    std::fprintf(stderr, "esp32_live: socket path too long (max %zu bytes)\n", bridge::kMaxSocketPath);
    return 2;
  }
  std::signal(SIGPIPE, SIG_IGN);

  static std::vector<int16_t> hold(2 * 256);  // no audio stream; Master wants a buffer
  bridge::Master::Config cfg;
  cfg.hold = hold.data();
  cfg.holdFrames = 256;
  cfg.build = "esp32_live";
  cfg.log = logLine;
  static bridge::Master m(link, cfg);
  master = &m;

  // The Teensy should play its synth, not wait for a stream: the master
  // sends stream.control start after every handshake, then its settings,
  // and an explicit engine.source wins (messages.md).
  bridge::Master::Setting src;
  src.type = msg::kEngineSource;
  src.p.v[0] = msg::kSrcSynth;
  master->set(src);

  std::thread(bridgeTask).detach();

  static BridgeBackend backend;
  SynthWindowOptions o;
  o.title = "esp32_live: Teensy synth over the bridge";
  o.volume = volume;
  runSynthWindow(backend, o);
}
