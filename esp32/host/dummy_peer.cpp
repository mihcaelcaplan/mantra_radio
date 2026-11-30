// Dummy Teensy for the ESP32 host sim: the bridge's SPI slave, as a normal
// program, until teensy_sim grows its own --bridge input.
//
// Runs the real audio engine (teensy/lib/engine, unmodified) on a simulated
// I2S clock: audio.frames go into Engine::fifo(), Engine::render() pulls a
// block every 2.9 ms of wall time, so fifo fill, buffering, underruns and
// drift corrections are the engine's own. Replies carry credit, link.hello
// and engine.stats every 100 ms. The rendered audio is discarded (or
// written to stdout with --pcm: s16le stereo 44.1 kHz).
//
// --version N sends frames with major version N (to test the mismatch
// path). --reset-at S restarts the link state at S seconds (seq from 0,
// link.hello again), as a Teensy reset would look from the ESP32.
//
// --virtual: the I2S clock follows the master's sim.clock instead of the
// wall clock (blocks are rendered up to that time before the frame's audio
// is pushed), and the peer exits when the master disconnects.
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "bridge/frame.h"
#include "bridge/link_test.h"
#include "bridge/message.h"
#include "bridge/packer.h"
#include "engine.h"
#include "bridge/protocol.h"
#include "socket_transport.h"

namespace {
volatile std::sig_atomic_t gStop = 0;
void onSignal(int) { gStop = 1; }
}  // namespace

int main(int argc, char** argv) {
  std::string sock = "/tmp/mantra_bridge.sock";
  bool pcm = false;
  bool virt = false;
  unsigned version = bridge::kVersion;
  double resetAt = -1;
  double seconds = 0;  // 0: run until interrupted
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--sock" && i + 1 < argc) sock = argv[++i];
    else if (a == "--pcm") pcm = true;
    else if (a == "--virtual") virt = true;
    else if (a == "--version" && i + 1 < argc) version = unsigned(std::atoi(argv[++i]));
    else if (a == "--reset-at" && i + 1 < argc) resetAt = std::atof(argv[++i]);
    else if (a == "--seconds" && i + 1 < argc) seconds = std::atof(argv[++i]);
    else {
      std::fprintf(stderr, "usage: dummy_peer [--sock PATH] [--pcm] [--seconds S] [--virtual] [--version N] [--reset-at S]\n");
      return 2;
    }
  }
  std::signal(SIGINT, onSignal);
  std::signal(SIGTERM, onSignal);
  std::signal(SIGPIPE, SIG_IGN);

  static Engine engine;  // ~64 KB fifo: static, like the firmware
  engine.setSource(Engine::Source::Silence);  // until stream.control start

  if (sock.size() > bridge::kMaxSocketPath) {
    std::fprintf(stderr, "dummy_peer: socket path too long (%zu bytes, max %zu): %s\n", sock.size(),
                 bridge::kMaxSocketPath, sock.c_str());
    return 2;
  }
  bridge::SocketSlave link;
  if (!link.listen(sock.c_str())) {
    std::fprintf(stderr, "dummy_peer: can't listen on %s\n", sock.c_str());
    return 1;
  }
  std::fprintf(stderr, "dummy_peer: listening on %s\n", sock.c_str());

  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  uint64_t simSamples = 0;  // --virtual: the master's clock, from sim.clock
  auto elapsed = [&] {
    return virt ? double(simSamples) / Engine::kSampleRate
                : std::chrono::duration<double>(clock::now() - t0).count();
  };
  bool everConnected = false;

  uint8_t rx[bridge::kTransferSize], tx[bridge::kTransferSize], payload[bridge::kMaxPayload];
  uint16_t seq = 0;
  uint32_t crcErrors = 0, pushDrops = 0;
  bool sayHello = true;  // after (re)start, replies carry link.hello
  bool mismatch = false; // the master's major version differs: answer link.error 1 only
  uint16_t lastAccepted = 0;  // reliable batches: rack
  bridge::LinkTestResponder linkTest;  // bench mode: answers link.test
  uint32_t batches = 0, streamStarts = 0, settingsRx = 0;
  double nextStats = 0;
  uint64_t blocksDone = 0;

  auto buildReply = [&](bool withStats) {
    bridge::MessageWriter w(payload);
    if (linkTest.active()) {
      linkTest.addReply(w);
      withStats = false;
    } else if (mismatch) {
      uint8_t* b = w.reserve(bridge::msg::kError, 4);
      if (b) { b[0] = 1; b[1] = static_cast<uint8_t>(version); bridge::putU16(b + 2, 0); }
      withStats = false;
    } else if (sayHello) {
      bridge::msg::Hello h;
      h.caps = 1;  // stream
      std::snprintf(h.build, sizeof(h.build), "dummy_peer");
      uint8_t* b = w.reserve(bridge::msg::kHello, bridge::msg::kHelloSize);
      if (b) bridge::msg::encode(h, b);
    }
    if (withStats) {
      bridge::msg::EngineStats s;
      const Engine::Stats& es = engine.stats();
      s.blocks = es.blocks;
      s.underruns = es.underruns;
      s.dropped = es.dropped;
      s.repeated = es.repeated;
      s.fifoFill = static_cast<uint16_t>(engine.fifo().size());
      s.buffering = engine.buffering() ? 1 : 0;
      s.source = 3;  // Stream
      s.crcErrors = static_cast<uint16_t>(crcErrors);
      uint8_t* b = w.reserve(bridge::msg::kEngineStats, bridge::msg::kEngineStatsSize);
      if (b) bridge::msg::encode(s, b);
    }
    bridge::Header h;
    h.version = static_cast<uint8_t>(version);
    h.seq = seq++;
    h.rack = lastAccepted;
    h.credit = static_cast<uint16_t>(Engine::kFifoFrames - engine.fifo().size());
    h.len = static_cast<uint16_t>(w.size());
    bridge::encodeTransfer(h, payload, tx);
  };

  buildReply(false);
  link.arm(tx);  // setup(): the first reply, READY up once a master connects

  int16_t l[Engine::kBlock], r[Engine::kBlock], inter[2 * Engine::kBlock];
  // Simulated I2S clock: render every block that is due by elapsed().
  auto renderDue = [&] {
    const uint64_t due = static_cast<uint64_t>(elapsed() * Engine::kSampleRate / Engine::kBlock);
    while (blocksDone < due) {
      engine.render(l, r);
      ++blocksDone;
      if (pcm) {
        for (size_t i = 0; i < Engine::kBlock; ++i) { inter[2 * i] = l[i]; inter[2 * i + 1] = r[i]; }
        std::fwrite(inter, sizeof(inter), 1, stdout);
      }
    }
  };

  while (!gStop && (virt || seconds <= 0 || elapsed() < seconds)) {
    if (!virt) renderDue();

    // loop(): poll, dispatch, arm.
    if (link.connected()) everConnected = true;
    if (!link.poll(rx)) {
      if (virt && everConnected && !link.connected()) break;  // master done
      std::this_thread::sleep_for(std::chrono::microseconds(100));
      continue;
    }
    bridge::Header h;
    const uint8_t* p = nullptr;
    const bridge::DecodeError de = bridge::decode(rx, sizeof(rx), h, p);
    linkTest.received(de, h, p);
    if (de != bridge::DecodeError::None) {
      ++crcErrors;
    } else if (h.version != version) {
      if (!mismatch) std::fprintf(stderr, "dummy_peer: version mismatch: master major %u, ours %u\n",
                                  unsigned(h.version), version);
      mismatch = true;
    } else {
      bridge::Message m;
      if (virt) {  // the frame arrives at the master's time: render up to it first
        bridge::MessageReader clk(p, h.len);
        while (clk.next(m)) {
          uint64_t t;
          if (m.type == bridge::msg::kSimClock && bridge::msg::decodeClock(m, t) && t > simSamples) simSamples = t;
        }
        renderDue();
      }
      // Reliable batch: new if rseq = next(last accepted), else a duplicate.
      bool newBatch = false;
      if (h.flags & bridge::kFlagReliable) {
        newBatch = h.rseq == bridge::nextRseq(lastAccepted);
        if (newBatch) {
          lastAccepted = h.rseq;
          ++batches;
        }
      }
      bridge::MessageReader rd(p, h.len);
      bool masterHello = false;
      while (rd.next(m)) {
        if (bridge::msg::isReliable(m.type) && !newBatch) continue;  // duplicate: skip R messages
        if (m.type == bridge::msg::kHello) {
          masterHello = true;
          lastAccepted = 0;  // a handshake restarts the batch count
        }
        if (m.type == bridge::msg::kSynthParam || m.type == bridge::msg::kFxParam) ++settingsRx;  // new batches only
        if (m.type == bridge::msg::kStreamControl && m.n >= 1 && m.body[0] == bridge::msg::kStreamStart) {
          ++streamStarts;
          engine.setSource(Engine::Source::Stream);
        }
        if (m.type == bridge::msg::kAudioFrames && m.n >= 4) {
          const size_t count = bridge::getU16(m.body);
          if (m.n < 4 + 4 * count) continue;
          Frame frames[bridge::kMaxAudioFrames];
          const size_t n = count < bridge::kMaxAudioFrames ? count : bridge::kMaxAudioFrames;
          for (size_t i = 0; i < n; ++i) {
            frames[i].l = static_cast<int16_t>(bridge::getU16(m.body + 4 + 4 * i));
            frames[i].r = static_cast<int16_t>(bridge::getU16(m.body + 6 + 4 * i));
          }
          pushDrops += static_cast<uint32_t>(n - engine.fifo().push(frames, n));
        }
      }
      sayHello = masterHello;  // answer hellos; stop once the master stops
    }
    const double now = elapsed();
    if (resetAt >= 0 && now >= resetAt) {  // as if the Teensy rebooted
      std::fprintf(stderr, "dummy_peer: simulated reset at %.2f s\n", now);
      resetAt = -1;
      seq = 0;
      sayHello = true;
    }
    const bool withStats = now >= nextStats;
    if (withStats) nextStats = now + 0.1;
    buildReply(withStats);
    link.arm(tx);
  }

  const Engine::Stats& es = engine.stats();
  std::fprintf(stderr,
               "dummy_peer: done. blocks %u, underruns %u, drift -%u/+%u, fifo push drops %u, "
               "bad frames %u, backstops %u, batches %u, stream starts %u, settings %u, link tests ok %u\n",
               es.blocks, es.underruns, es.dropped, es.repeated, pushDrops, crcErrors, link.backstops(),
               batches, streamStarts, settingsRx, linkTest.counters().ok);
  return 0;
}
