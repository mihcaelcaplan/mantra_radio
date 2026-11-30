// Dummy Teensy for the ESP32 host sim: the bridge's SPI slave, as a normal
// program, until teensy_sim grows its own --bridge input.
//
// Runs the real audio engine (teensy/lib/engine, unmodified) on a simulated
// I2S clock: audio.frames go into Engine::fifo(), Engine::render() pulls a
// block every 2.9 ms of wall time, so fifo fill, buffering, underruns and
// drift corrections are the engine's own. Replies carry credit, link.hello
// and engine.stats every 100 ms. The rendered audio is discarded (or
// written to stdout with --pcm: s16le stereo 44.1 kHz).
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "bridge/frame.h"
#include "bridge/message.h"
#include "bridge/packer.h"
#include "engine.h"
#include "sim_proto.h"
#include "socket_transport.h"

namespace {
volatile std::sig_atomic_t gStop = 0;
void onSignal(int) { gStop = 1; }
}  // namespace

int main(int argc, char** argv) {
  std::string sock = "/tmp/mantra_bridge.sock";
  bool pcm = false;
  double seconds = 0;  // 0: run until interrupted
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--sock" && i + 1 < argc) sock = argv[++i];
    else if (a == "--pcm") pcm = true;
    else if (a == "--seconds" && i + 1 < argc) seconds = std::atof(argv[++i]);
    else {
      std::fprintf(stderr, "usage: dummy_peer [--sock PATH] [--pcm] [--seconds S]\n");
      return 2;
    }
  }
  std::signal(SIGINT, onSignal);
  std::signal(SIGTERM, onSignal);
  std::signal(SIGPIPE, SIG_IGN);

  static Engine engine;  // ~64 KB fifo: static, like the firmware
  engine.setSource(Engine::Source::Stream);

  bridge::SocketSlave link;
  if (!link.listen(sock.c_str())) {
    std::fprintf(stderr, "dummy_peer: can't listen on %s\n", sock.c_str());
    return 1;
  }
  std::fprintf(stderr, "dummy_peer: listening on %s\n", sock.c_str());

  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  auto elapsed = [&] { return std::chrono::duration<double>(clock::now() - t0).count(); };

  uint8_t rx[bridge::kTransferSize], tx[bridge::kTransferSize], payload[bridge::kMaxPayload];
  uint16_t seq = 0;
  uint32_t crcErrors = 0, pushDrops = 0;
  bool sayHello = true;  // after (re)start, replies carry link.hello
  double nextStats = 0;
  uint64_t blocksDone = 0;

  auto buildReply = [&](bool withStats) {
    bridge::MessageWriter w(payload);
    if (sayHello) {
      sim::Hello h;
      h.caps = 1;  // stream
      std::snprintf(h.build, sizeof(h.build), "dummy_peer");
      uint8_t* b = w.reserve(sim::kHello, sim::kHelloSize);
      if (b) sim::encodeHello(h, b);
    }
    if (withStats) {
      sim::EngineStats s;
      const Engine::Stats& es = engine.stats();
      s.blocks = es.blocks;
      s.underruns = es.underruns;
      s.dropped = es.dropped;
      s.repeated = es.repeated;
      s.fifoFill = static_cast<uint16_t>(engine.fifo().size());
      s.buffering = engine.buffering() ? 1 : 0;
      s.source = 3;  // Stream
      s.crcErrors = static_cast<uint16_t>(crcErrors);
      uint8_t* b = w.reserve(sim::kEngineStats, sim::kEngineStatsSize);
      if (b) sim::encodeStats(s, b);
    }
    bridge::Header h;
    h.seq = seq++;
    h.credit = static_cast<uint16_t>(Engine::kFifoFrames - engine.fifo().size());
    h.len = static_cast<uint16_t>(w.size());
    bridge::encodeTransfer(h, payload, tx);
  };

  buildReply(false);
  link.arm(tx);  // setup(): the first reply, READY up once a master connects

  int16_t l[Engine::kBlock], r[Engine::kBlock], inter[2 * Engine::kBlock];
  while (!gStop && (seconds <= 0 || elapsed() < seconds)) {
    // Simulated I2S clock: render every block that is due.
    const uint64_t due = static_cast<uint64_t>(elapsed() * Engine::kSampleRate / Engine::kBlock);
    while (blocksDone < due) {
      engine.render(l, r);
      ++blocksDone;
      if (pcm) {
        for (size_t i = 0; i < Engine::kBlock; ++i) { inter[2 * i] = l[i]; inter[2 * i + 1] = r[i]; }
        std::fwrite(inter, sizeof(inter), 1, stdout);
      }
    }

    // loop(): poll, dispatch, arm.
    if (!link.poll(rx)) {
      std::this_thread::sleep_for(std::chrono::microseconds(100));
      continue;
    }
    bridge::Header h;
    const uint8_t* p;
    if (bridge::decode(rx, sizeof(rx), h, p) != bridge::DecodeError::None) {
      ++crcErrors;
    } else {
      bridge::MessageReader rd(p, h.len);
      bridge::Message m;
      bool masterHello = false;
      while (rd.next(m)) {
        if (m.type == sim::kHello) masterHello = true;
        if (m.type == sim::kAudio && m.n >= 4) {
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
    const bool withStats = now >= nextStats;
    if (withStats) nextStats = now + 0.1;
    buildReply(withStats);
    link.arm(tx);
  }

  const Engine::Stats& es = engine.stats();
  std::fprintf(stderr,
               "dummy_peer: done. blocks %u, underruns %u, drift -%u/+%u, fifo push drops %u, "
               "bad frames %u, backstops %u\n",
               es.blocks, es.underruns, es.dropped, es.repeated, pushDrops, crcErrors, link.backstops());
  return 0;
}
