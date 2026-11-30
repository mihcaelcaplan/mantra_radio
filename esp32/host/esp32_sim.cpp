// ESP32 host sim: the bridge's SPI master, as a normal program.
//
// A WAV file (or a sine) stands in for A2DP. Audio "arrives" in real time,
// smoothly or in bursts (--burst MS: everything for MS ms at once, like SBC
// packets after a radio gap), goes into the 16 KB hold buffer, and is
// forwarded through FramePacker as fast as the Teensy's credit allows.
// Runs the link.hello handshake and prints the telemetry that comes back.
//
//   ./build/dummy_peer &                      # or teensy_sim --bridge
//   ./build/esp32_sim --in song.wav --burst 60 --seconds 10
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "bridge/frame.h"
#include "bridge/message.h"
#include "bridge/packer.h"
#include "sim_proto.h"
#include "socket_transport.h"
#include "wav.h"

namespace {

constexpr double kRate = 44100.0;
constexpr size_t kHoldFrames = 4096;  // 16 KB: one A2DP burst after a gap
constexpr size_t kBlock = 128;

struct Options {
  std::string sock = "/tmp/mantra_bridge.sock";
  std::string in;
  double burstMs = 0;  // 0: smooth arrival
  double seconds = 10;
  bool quiet = false;
};

void usage() {
  std::fprintf(stderr,
               "usage: esp32_sim [--sock PATH] [--in FILE.wav] [--burst MS] [--seconds S] [--quiet]\n");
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
    else { usage(); return false; }
  }
  return true;
}

// The hold buffer: newest audio in, oldest out; full means drop the oldest.
struct Hold {
  std::vector<int16_t> buf = std::vector<int16_t>(2 * kHoldFrames);
  size_t head = 0, size = 0;
  uint64_t droppedFrames = 0;

  void push(int16_t l, int16_t r) {
    if (size == kHoldFrames) {  // A2DP can't be paused: lose the oldest
      head = (head + 1) % kHoldFrames;
      --size;
      ++droppedFrames;
    }
    size_t i = (head + size) % kHoldFrames;
    buf[2 * i] = l;
    buf[2 * i + 1] = r;
    ++size;
  }
  // Copies up to n frames out (interleaved), without removing them.
  size_t peek(int16_t* out, size_t n) const {
    n = n < size ? n : size;
    for (size_t k = 0; k < n; ++k) {
      size_t i = (head + k) % kHoldFrames;
      out[2 * k] = buf[2 * i];
      out[2 * k + 1] = buf[2 * i + 1];
    }
    return n;
  }
  void pop(size_t n) {
    head = (head + n) % kHoldFrames;
    size -= n;
  }
};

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

  bridge::SocketMaster link;
  if (!link.connect(opt.sock.c_str(), 5000)) {
    std::fprintf(stderr, "esp32_sim: no bridge peer at %s\n", opt.sock.c_str());
    return 1;
  }
  std::fprintf(stderr, "esp32_sim: connected to %s, %s, %s\n", opt.sock.c_str(),
               opt.in.empty() ? "440 Hz sine" : opt.in.c_str(),
               opt.burstMs > 0 ? ("bursts every " + std::to_string(int(opt.burstMs)) + " ms").c_str() : "smooth arrival");

  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  auto elapsed = [&] { return std::chrono::duration<double>(clock::now() - t0).count(); };

  Hold hold;
  uint64_t arrived = 0;    // frames delivered by "Bluetooth" so far
  uint64_t sentFrames = 0;
  uint16_t seq = 0;
  bool peerHello = false;
  sim::Hello peer;
  sim::EngineStats stats;
  bool haveStats = false;
  int64_t creditEst = 0;   // free frames in the Teensy fifo, as far as we know
  uint32_t transfers = 0, timeouts = 0, badReplies = 0, transfersThisSec = 0;
  double lastXfer = -1, nextReport = 1.0;

  uint8_t payload[bridge::kMaxPayload], tx[bridge::kTransferSize], rx[bridge::kTransferSize];
  int16_t audio[2 * bridge::kMaxAudioFrames];

  while (!gStop && elapsed() < opt.seconds) {
    const double now = elapsed();

    // 1. Bluetooth delivers: smooth, or everything up to the last burst edge.
    double deliveredUntil = now;
    if (opt.burstMs > 0) deliveredUntil = std::floor(now * 1000.0 / opt.burstMs) * opt.burstMs / 1000.0;
    const uint64_t due = static_cast<uint64_t>(deliveredUntil * kRate);
    while (arrived < due) {
      size_t i = arrived % srcFrames;
      hold.push(src[2 * i], src[2 * i + 1]);
      ++arrived;
    }

    // 2. Decide whether to run a transfer now.
    const bool canSendAudio = peerHello && hold.size > 0 && creditEst >= static_cast<int64_t>(
        hold.size < kBlock ? hold.size : kBlock);
    const bool backToBack = canSendAudio && hold.size > kBlock;
    const double since = lastXfer < 0 ? 1e9 : now - lastXfer;
    const bool due2_9 = canSendAudio && since >= kBlock / kRate;
    const bool idle = since >= 0.010;  // handshake, telemetry, credit refresh
    if (!(backToBack || due2_9 || idle)) {
      std::this_thread::sleep_for(std::chrono::microseconds(200));
      continue;
    }

    // 3. Build the frame: (no batch yet) hello until the peer answers, then audio.
    bridge::FramePacker pk(payload);
    if (!peerHello) {
      sim::Hello h;
      std::snprintf(h.build, sizeof(h.build), "esp32_sim");
      uint8_t* b = pk.writer().reserve(sim::kHello, sim::kHelloSize);
      if (b) sim::encodeHello(h, b);
    }
    size_t sentNow = 0;
    if (peerHello && creditEst > 0) {
      size_t want = hold.size;
      if (want > static_cast<size_t>(creditEst)) want = static_cast<size_t>(creditEst);
      size_t n = hold.peek(audio, want < bridge::kMaxAudioFrames ? want : bridge::kMaxAudioFrames);
      sentNow = pk.addAudio(audio, n);
    }
    bridge::Header h;
    h.seq = seq++;
    h.len = static_cast<uint16_t>(pk.size());
    bridge::encodeTransfer(h, payload, tx);

    // 4. Transfer.
    if (!link.transfer(tx, rx, 50)) {
      ++timeouts;
      if (!link.connected()) {
        std::fprintf(stderr, "esp32_sim: link lost, reconnecting\n");
        peerHello = false;
        creditEst = 0;
        if (!link.connect(opt.sock.c_str(), 5000)) break;
      }
      continue;
    }
    lastXfer = now;
    ++transfers;
    ++transfersThisSec;
    if (sentNow) {
      hold.pop(sentNow);
      sentFrames += sentNow;
    }

    // 5. The reply: credit, hello, telemetry. Its credit predates this
    // transfer's audio, so subtract what we just sent.
    bridge::Header rh;
    const uint8_t* rp;
    if (bridge::decode(rx, sizeof(rx), rh, rp) != bridge::DecodeError::None) {
      ++badReplies;
      creditEst -= static_cast<int64_t>(sentNow);
      continue;
    }
    creditEst = static_cast<int64_t>(rh.credit) - static_cast<int64_t>(sentNow);
    bridge::MessageReader rd(rp, rh.len);
    bridge::Message m;
    while (rd.next(m)) {
      if (m.type == sim::kHello && sim::decodeHello(m, peer)) {
        if (!peerHello) std::fprintf(stderr, "esp32_sim: handshake ok, peer \"%s\" v%u.%u\n", peer.build,
                                     unsigned(rh.version), unsigned(peer.versionMinor));
        peerHello = true;
      } else if (m.type == sim::kEngineStats && sim::decodeStats(m, stats)) {
        haveStats = true;
      } else if (m.type == sim::kLog) {
        std::fprintf(stderr, "peer: %.*s\n", int(m.n), reinterpret_cast<const char*>(m.body));
      }
    }

    if (!opt.quiet && now >= nextReport) {
      nextReport += 1.0;
      std::fprintf(stderr, "t=%4.1fs  xfer/s %4u  hold %4zu (dropped %llu)  sent %llu",
                   now, transfersThisSec, hold.size, (unsigned long long)hold.droppedFrames,
                   (unsigned long long)sentFrames);
      if (haveStats)
        std::fprintf(stderr, "  | teensy fifo %5u%s  underruns %u  drift -%u/+%u  crc %u",
                     unsigned(stats.fifoFill), stats.buffering ? " (buffering)" : "", stats.underruns,
                     stats.dropped, stats.repeated, unsigned(stats.crcErrors));
      std::fprintf(stderr, "\n");
      transfersThisSec = 0;
    }
  }

  std::fprintf(stderr,
               "esp32_sim: done. transfers %u, timeouts %u, bad replies %u, frames sent %llu, "
               "hold drops %llu, handshake %s\n",
               transfers, timeouts, badReplies, (unsigned long long)sentFrames,
               (unsigned long long)hold.droppedFrames, peerHello ? "ok" : "NEVER");
  if (haveStats)
    std::fprintf(stderr, "esp32_sim: teensy underruns %u, drift corrections -%u/+%u\n", stats.underruns,
                 stats.dropped, stats.repeated);
  return peerHello ? 0 : 1;
}
