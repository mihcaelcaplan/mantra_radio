// ESP32 host sim: the bridge's SPI master, as a normal program.
//
// The protocol logic is bridge::Master (shared/bridge), the same code the
// firmware runs (esp32/src/bridge_task.cpp). This file only supplies what
// the board would: an audio source, a clock, and a transport (a Unix
// socket instead of SPI).
//
// A WAV file (or a sine) stands in for A2DP. Audio "arrives" in real time,
// smoothly or in bursts (--burst MS: everything for MS ms at once, like SBC
// packets after a radio gap), and Master forwards it as fast as the
// Teensy's credit allows. Telemetry from the peer is printed each second.
//
//   ./build/dummy_peer &                      # or teensy_sim --bridge
//   ./build/esp32_sim --in song.wav --burst 60 --seconds 10
//
// --virtual runs on simulated time instead of the wall clock: time advances
// in fixed steps, each transfer costs its SPI time (1024 bytes at 10 MHz),
// and every frame carries sim.clock so the peer's I2S clock follows. The
// outcome then doesn't depend on machine load (for tests); it runs as fast
// as the two processes can go.
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "bridge/master.h"
#include "bridge/protocol.h"
#include "bridge/settings_text.h"
#include "socket_transport.h"
#include "wav.h"

namespace {

constexpr double kRate = 44100.0;
constexpr size_t kHoldFrames = 8192;  // 32 KB, 186 ms: a gap of >= 100 ms arriving at once
constexpr double kTransferSec = bridge::kTransferSize * 8 / 10e6;  // 0.82 ms at 10 MHz
constexpr double kStepSec = 100e-6;                              // virtual idle step

struct Options {
  std::string sock = "/tmp/mantra_bridge.sock";
  std::string in;
  double burstMs = 0;  // 0: smooth arrival
  double seconds = 10;
  bool quiet = false;
  bool virt = false;
  bool linkTest = false;
  std::vector<std::string> sets;  // --set name=v1,v2 (repeatable)
};

void usage() {
  std::fprintf(stderr,
               "usage: esp32_sim [--sock PATH] [--in FILE.wav] [--burst MS] [--seconds S] [--quiet] [--virtual] [--link-test]\n"
               "                 [--set NAME=V1,V2...]...   e.g. --set filter=1200,0.3 --set source=synth\n");
}

bool parse(int argc, char** argv, Options& o) {
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto val = [&](const char* name) -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "%s needs a value\n", name);
        return nullptr;
      }
      return argv[++i];
    };
    if (a == "--sock") { const char* v = val("--sock"); if (!v) return false; o.sock = v; }
    else if (a == "--in") { const char* v = val("--in"); if (!v) return false; o.in = v; }
    else if (a == "--burst") { const char* v = val("--burst"); if (!v) return false; o.burstMs = std::atof(v); }
    else if (a == "--seconds") { const char* v = val("--seconds"); if (!v) return false; o.seconds = std::atof(v); }
    else if (a == "--quiet") o.quiet = true;
    else if (a == "--virtual") o.virt = true;
    else if (a == "--link-test") o.linkTest = true;
    else if (a == "--set") { const char* v = val("--set"); if (!v) return false; o.sets.push_back(v); }
    else { usage(); return false; }
  }
  return true;
}

void logLine(const char* line, void*) { std::fprintf(stderr, "esp32_sim: %s\n", line); }

// --virtual: every frame carries the master's time (host only, sim.clock).
void addClock(bridge::MessageWriter& w, double now, void*) {
  uint8_t* b = w.reserve(bridge::msg::kSimClock, bridge::msg::kSimClockSize);
  if (b) bridge::msg::encodeClock(static_cast<uint64_t>(now * kRate), b);
}

volatile std::sig_atomic_t gStop = 0;
void onSignal(int) { gStop = 1; }

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  if (!parse(argc, argv, opt)) return 2;
  std::signal(SIGINT, onSignal);
  std::signal(SIGPIPE, SIG_IGN);

  // Source audio.
  std::vector<int16_t> src;  // interleaved stereo
  if (!opt.in.empty()) {
    std::string err;
    if (!wav::load(opt.in, src, err)) {
      std::fprintf(stderr, "esp32_sim: %s: %s\n", opt.in.c_str(), err.c_str());
      return 1;
    }
  } else {
    const size_t n = static_cast<size_t>(kRate);  // 1 s of 440 Hz, looped
    src.resize(2 * n);
    for (size_t i = 0; i < n; ++i) {
      int16_t s = static_cast<int16_t>(12000 * std::sin(2 * M_PI * 440.0 * i / kRate));
      src[2 * i] = src[2 * i + 1] = s;
    }
  }
  const size_t srcFrames = src.size() / 2;

  if (opt.sock.size() > bridge::kMaxSocketPath) {
    std::fprintf(stderr, "esp32_sim: socket path too long (%zu bytes, max %zu): %s\n", opt.sock.size(),
                 bridge::kMaxSocketPath, opt.sock.c_str());
    return 2;
  }
  bridge::SocketMaster link;
  if (!link.connect(opt.sock.c_str(), 5000)) {
    std::fprintf(stderr, "esp32_sim: no bridge peer at %s\n", opt.sock.c_str());
    return 1;
  }
  std::fprintf(stderr, "esp32_sim: connected to %s, %s, %s, %s time\n", opt.sock.c_str(),
               opt.in.empty() ? "440 Hz sine" : opt.in.c_str(),
               opt.burstMs > 0 ? ("bursts every " + std::to_string(int(opt.burstMs)) + " ms").c_str() : "smooth arrival",
               opt.virt ? "virtual" : "real");

  std::vector<int16_t> hold(2 * kHoldFrames);
  bridge::Master::Config cfg;
  cfg.hold = hold.data();
  cfg.holdFrames = kHoldFrames;
  // In virtual mode the peer may be slow under load; that only costs wall
  // time, never a different outcome, so wait for it generously.
  cfg.timeoutMs = opt.virt ? 10000 : 50;
  cfg.build = "esp32_sim";
  cfg.log = logLine;
  if (opt.virt) cfg.hook = addClock;
  cfg.linkTest = opt.linkTest;
  bridge::Master master(link, cfg);
  for (const std::string& kv : opt.sets) {  // queued now, sent after the handshake
    const size_t eq = kv.find('=');
    const std::string name = kv.substr(0, eq);
    const std::string values = eq == std::string::npos ? "" : kv.substr(eq + 1);
    bridge::Master::Setting s;
    const char* err = "";
    if (!bridge::text::parse(name.c_str(), values.c_str(), s, err) || !master.set(s)) {
      std::fprintf(stderr, "esp32_sim: --set %s: %s\n", kv.c_str(), err);
      return 2;
    }
  }

  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  double vt = 0;  // virtual time, --virtual only
  auto elapsed = [&] { return opt.virt ? vt : std::chrono::duration<double>(clock::now() - t0).count(); };

  uint64_t arrived = 0;  // frames delivered by "Bluetooth" so far
  uint32_t lastTransfers = 0;
  double nextReport = 1.0;

  while (!gStop && elapsed() < opt.seconds) {
    const double now = elapsed();

    // 1. Bluetooth delivers: smooth, or everything up to the last burst edge.
    double deliveredUntil = now;
    if (opt.burstMs > 0) deliveredUntil = std::floor(now * 1000.0 / opt.burstMs) * opt.burstMs / 1000.0;
    const uint64_t due = static_cast<uint64_t>(deliveredUntil * kRate);
    while (arrived < due) {
      master.pushAudio(&src[2 * (arrived % srcFrames)], 1);
      ++arrived;
    }

    // 2. The protocol: maybe one transfer.
    const bridge::Master::Result r = master.poll(now);
    if (r == bridge::Master::Result::Idle) {
      if (opt.virt) vt += kStepSec;
      else std::this_thread::sleep_for(std::chrono::microseconds(200));
      continue;
    }
    if (opt.virt) vt += kTransferSec;  // the bus was busy for the transfer
    if (r == bridge::Master::Result::Failed && !link.connected()) {
      std::fprintf(stderr, "esp32_sim: link lost, reconnecting\n");
      master.linkLost();
      if (!link.connect(opt.sock.c_str(), 5000)) break;
      continue;
    }

    if (!opt.quiet && now >= nextReport) {
      nextReport += 1.0;
      const bridge::Master::Stats& s = master.stats();
      std::fprintf(stderr, "t=%4.1fs  xfer/s %4u  hold %4zu (dropped %llu)  sent %llu", now,
                   s.transfers - lastTransfers, master.held(), (unsigned long long)s.holdDrops,
                   (unsigned long long)s.sentFrames);
      lastTransfers = s.transfers;
      if (const bridge::msg::EngineStats* p = master.peerStats())
        std::fprintf(stderr, "  | teensy fifo %5u%s  underruns %u  drift -%u/+%u  crc %u", unsigned(p->fifoFill),
                     p->buffering ? " (buffering)" : "", p->underruns, p->dropped, p->repeated,
                     unsigned(p->crcErrors));
      std::fprintf(stderr, "\n");
    }
  }

  if (opt.linkTest) {  // the firmware's link-test line, for one step
    const bridge::msg::LinkTestCounters& rx = master.linkTestReceived();
    const bridge::msg::LinkTestCounters* rep = master.linkTestReport();
    const uint32_t sent = master.linkTestSent();
    const bool ok = rep && bridge::msg::linkTestPass(*rep, sent) && bridge::msg::linkTestPass(rx, sent);
    std::fprintf(stderr, "esp32_sim: linktest %s  sent %u | ", ok ? "PASS" : "FAIL", unsigned(sent));
    if (rep)
      std::fprintf(stderr, "teensy ok %u crc %u pattern %u missed %u dup %u", unsigned(rep->ok),
                   unsigned(rep->crcErrors), unsigned(rep->patternErrors), unsigned(rep->missed),
                   unsigned(rep->duplicates));
    else
      std::fprintf(stderr, "teensy no report");
    std::fprintf(stderr, " | esp32 ok %u crc %u pattern %u missed %u dup %u\n", unsigned(rx.ok),
                 unsigned(rx.crcErrors), unsigned(rx.patternErrors), unsigned(rx.missed), unsigned(rx.duplicates));
    return ok ? 0 : 1;
  }

  const bridge::Master::Stats& s = master.stats();
  std::fprintf(stderr,
               "esp32_sim: done. transfers %u, timeouts %u, bad replies %u, stale replies %u, "
               "peer resets %u, re-handshakes %u, batches acked %u, settings acked %u (pending %zu), "
               "frames sent %llu, hold drops %llu, handshake %s\n",
               s.transfers, s.timeouts, s.badReplies, s.staleReplies, s.peerResets, s.rehandshakes,
               s.batchesAcked, master.settingsAcked(), master.settingsPending(), (unsigned long long)s.sentFrames,
               (unsigned long long)s.holdDrops,
               master.versionMismatch() ? "VERSION MISMATCH" : master.linked() ? "ok" : "NEVER");
  if (const bridge::msg::EngineStats* p = master.peerStats())
    std::fprintf(stderr, "esp32_sim: teensy underruns %u, drift corrections -%u/+%u\n", p->underruns, p->dropped,
                 p->repeated);
  return master.linked() && !master.versionMismatch() ? 0 : 1;
}
