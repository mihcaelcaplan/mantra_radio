// Host build of the Teensy audio engine. See docs/host-simulation.md.
//
// Stands in for the hardware layer in src/main.cpp:
//   I2S output -> raw PCM on stdout (s16le, stereo, 44.1 kHz, 128-frame blocks)
//   SGTL5000   -> stub that logs volume() and applies it in software
//   Bridge     -> either a WAV/raw file pushed into the engine fifo in
//                 bursts (optionally at a ppm clock offset, to exercise drift
//                 handling), or with --bridge the real bridge dispatcher
//                 (lib/bridge_slave) on a Unix socket, for the ESP32 host sim
//
//   ./build/teensy_sim | ffplay -f s16le -ar 44100 -ch_layout stereo -nodisp -
//   ./build/teensy_sim --in song.wav --ppm 200 | ffplay ...
//   ./build/teensy_sim --bridge /tmp/mantra_bridge.sock | ffplay ...   # then run esp32_sim
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <functional>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "bridge_slave.h"
#include "engine.h"
#include "socket_transport.h"
#include "synth_source.h"

namespace {

// Stub for AudioControlSGTL5000: logs calls, applies volume in software.
class SimCodec {
 public:
  explicit SimCodec(Engine& e) : engine_(e) {}
  void enable() { std::fprintf(stderr, "[sgtl5000] enable()\n"); }
  void volume(float v) {
    std::fprintf(stderr, "[sgtl5000] volume(%.2f)\n", v);
    engine_.setGain(v);
  }

 private:
  Engine& engine_;
};

// Stand-in for the SPI bridge: reads s16le stereo 44.1 kHz frames from a
// WAV or raw file and delivers them in bursts on a (possibly skewed) clock.
class FileBridge {
 public:
  static constexpr size_t kBurst = 512;

  bool open(const char* path) {
    f_ = std::fopen(path, "rb");
    if (!f_) return false;
    skipWavHeader();
    return true;
  }

  // Deliver every frame the producer clock says is due by `seconds`.
  void pump(Engine::Fifo& fifo, double seconds, double ppm) {
    if (!f_ || eof_) return;
    double due = seconds * Engine::kSampleRate * (1.0 + ppm * 1e-6);
    Frame buf[kBurst];
    while (sent_ + kBurst <= due) {
      size_t n = std::fread(buf, sizeof(Frame), kBurst, f_);
      if (n == 0) {
        eof_ = true;
        return;
      }
      overflow_ += n - fifo.push(buf, n);
      sent_ += n;
    }
  }

  bool eof() const { return eof_; }
  size_t overflow() const { return overflow_; }

 private:
  void skipWavHeader() {
    char riff[12];
    if (std::fread(riff, 1, 12, f_) != 12 || std::memcmp(riff, "RIFF", 4) != 0 ||
        std::memcmp(riff + 8, "WAVE", 4) != 0) {
      std::rewind(f_);  // raw PCM
      return;
    }
    char id[4];
    uint32_t len;
    while (std::fread(id, 1, 4, f_) == 4 && std::fread(&len, 4, 1, f_) == 1) {
      if (std::memcmp(id, "data", 4) == 0) return;
      std::fseek(f_, len + (len & 1), SEEK_CUR);
    }
    std::fprintf(stderr, "warning: no data chunk in WAV\n");
    eof_ = true;
  }

  FILE* f_ = nullptr;
  bool eof_ = false;
  double sent_ = 0;
  size_t overflow_ = 0;
};

// The board's BridgePlatform, on host: the sim renders in this same thread,
// so there is nothing to lock.
// With --virtual, time is the master's sim.clock: simClock() renders the
// engine up to it (through renderTo), and millis() follows rendered audio.
class SimPlatform : public BridgePlatform {
 public:
  bool virt = false;
  std::function<void(uint64_t)> renderTo;  // render blocks up to a sample count
  uint64_t samples = 0;                    // rendered so far (virtual time)

  uint32_t millis() override {
    if (virt) return static_cast<uint32_t>(samples * 1000 / Engine::kSampleRate);
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - start_)
                                     .count());
  }
  void simClock(uint64_t t) override {
    if (virt && renderTo) renderTo(t);
  }

 private:
  std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};

void usage() {
  std::fprintf(stderr,
               "usage: teensy_sim [options] > out.raw\n"
               "  --in FILE      stream source: WAV or raw (s16le stereo 44.1 kHz)\n"
               "  --bridge PATH  be the Teensy end of the bridge on a Unix socket\n"
               "                 (for esp32_sim); the ESP32 drives source, audio, MIDI\n"
               "  --virtual      with --bridge: run on the master's sim.clock (esp32_sim\n"
               "                 --virtual) instead of the wall clock; exit when it\n"
               "                 disconnects. Deterministic under load.\n"
               "  --source NAME  starting source with --bridge: synth (default), stream,\n"
               "                 tone or silence; the ESP32 can change it\n"
               "  --ppm N        producer clock offset in ppm (default 0)\n"
               "  --tone HZ      tone source at HZ (default 440, used when no --in)\n"
               "  --volume V     codec volume 0..1 (default 0.5)\n"
               "  --seconds S    stop after S seconds (default: forever / end of input)\n"
               "  --fast         don't pace output in real time\n");
}

}  // namespace

int main(int argc, char** argv) {
  const char* inPath = nullptr;
  const char* bridgePath = nullptr;
  std::string startSource = "synth";
  bool virt = false;
  double ppm = 0;
  float toneHz = 440.0f;
  float volume = 0.5f;
  double seconds = 0;
  bool fast = false;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> const char* {
      if (i + 1 >= argc) {
        usage();
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "--in") inPath = next();
    else if (a == "--bridge") bridgePath = next();
    else if (a == "--source") startSource = next();
    else if (a == "--virtual") virt = true;
    else if (a == "--ppm") ppm = std::atof(next());
    else if (a == "--tone") toneHz = static_cast<float>(std::atof(next()));
    else if (a == "--volume") volume = static_cast<float>(std::atof(next()));
    else if (a == "--seconds") seconds = std::atof(next());
    else if (a == "--fast") fast = true;
    else {
      usage();
      return a == "-h" || a == "--help" ? 0 : 2;
    }
  }

  if (isatty(STDOUT_FILENO)) {
    std::fprintf(stderr, "stdout is a terminal; pipe it to a player or a file\n");
    usage();
    return 2;
  }

  if (inPath && bridgePath) {
    std::fprintf(stderr, "--in and --bridge both feed the stream; pick one\n");
    return 2;
  }
  if (virt && !bridgePath) {
    std::fprintf(stderr, "--virtual needs --bridge (time comes from the master)\n");
    return 2;
  }
  if (bridgePath && fast) {
    std::fprintf(stderr, "--bridge runs in real time (the ESP32 sim does); drop --fast\n");
    return 2;
  }

  static Engine engine;  // static: the fifo is 64 KB
  static SynthSource synth;  // ~380 KB of effect buffers
  engine.setSynth(&synth);
  SimCodec codec(engine);
  FileBridge bridge;

  SimPlatform platform;
  bridge::SocketSlave socket;
  BridgeSlave slave(socket, engine, synth, platform, "teensy_sim");
  if (bridgePath) {
    std::signal(SIGPIPE, SIG_IGN);
    if (!socket.listen(bridgePath)) {
      std::fprintf(stderr, "can't listen on %s\n", bridgePath);
      return 1;
    }
    if (!synth.effectsOk()) std::fprintf(stderr, "ERROR: effects off, out of memory\n");
  }

  codec.enable();
  codec.volume(volume);
  engine.setToneFrequency(toneHz);

  if (inPath) {
    if (!bridge.open(inPath)) {
      std::perror(inPath);
      return 1;
    }
    engine.setSource(Engine::Source::Stream);
    std::fprintf(stderr, "source: stream from %s at %+.0f ppm\n", inPath, ppm);
  } else if (bridgePath) {
    Engine::Source src = Engine::Source::Synth;  // as the board's setup()
    if (startSource == "stream") src = Engine::Source::Stream;
    else if (startSource == "tone") src = Engine::Source::Tone;
    else if (startSource == "silence") src = Engine::Source::Silence;
    else if (startSource != "synth") {
      usage();
      return 2;
    }
    engine.setSource(src);
    slave.begin();
    std::fprintf(stderr, "bridge: listening on %s; source %s until the ESP32 says otherwise\n", bridgePath,
                 startSource.c_str());
  } else {
    engine.setSource(Engine::Source::Tone);
    std::fprintf(stderr, "source: tone %.1f Hz\n", toneHz);
  }

  const double blockSec = double(Engine::kBlock) / Engine::kSampleRate;
  const uint64_t maxBlocks = seconds > 0 ? uint64_t(seconds / blockSec) : UINT64_MAX;
  auto start = std::chrono::steady_clock::now();

  int16_t l[Engine::kBlock], r[Engine::kBlock];
  int16_t out[Engine::kBlock * 2];

  if (virt) {
    // Virtual time: no wall clock. Blocks render when a frame's sim.clock
    // says they're due (before its audio is applied); the loop just polls.
    uint64_t blocks = 0;
    bool outputOk = true;
    platform.virt = true;
    platform.renderTo = [&](uint64_t t) {
      while ((blocks + 1) * Engine::kBlock <= t && blocks < maxBlocks) {
        engine.render(l, r);
        ++blocks;
        platform.samples = blocks * Engine::kBlock;
        for (size_t i = 0; i < Engine::kBlock; ++i) out[2 * i] = l[i], out[2 * i + 1] = r[i];
        if (outputOk && std::fwrite(out, sizeof(out), 1, stdout) != 1) outputOk = false;
      }
    };
    bool everConnected = false;
    while (blocks < maxBlocks) {
      if (socket.connected()) everConnected = true;
      if (!slave.service()) {
        if (everConnected && !socket.connected()) break;  // the master is done
        std::this_thread::sleep_for(std::chrono::microseconds(50));
      }
    }
  }

  for (uint64_t b = 0; !virt && b < maxBlocks; ++b) {
    double now = b * blockSec;  // simulated I2S clock
    bridge.pump(engine.fifo(), now, ppm);

    // Input finished and drained: done.
    if (inPath && bridge.eof() && engine.fifo().size() < Engine::kBlock) break;

    engine.render(l, r);
    for (size_t i = 0; i < Engine::kBlock; ++i) {
      out[2 * i] = l[i];
      out[2 * i + 1] = r[i];
    }
    if (std::fwrite(out, sizeof(out), 1, stdout) != 1) break;  // player closed

    if (!fast) {
      const auto due = start + std::chrono::duration<double>((b + 1) * blockSec);
      if (bridgePath) {
        // loop() until the next block is due: the dispatcher runs between
        // audio blocks, as on the board.
        while (std::chrono::steady_clock::now() < due) {
          if (!slave.service()) std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
      } else {
        std::this_thread::sleep_until(due);
      }
    }
  }
  std::fflush(stdout);

  const Engine::Stats& st = engine.stats();
  std::fprintf(stderr, "blocks %u  underruns %u  dropped %u  repeated %u  overflow %zu\n",
               st.blocks, st.underruns, st.dropped, st.repeated, bridge.overflow());
  if (bridgePath) {
    const BridgeSlave::Stats& b = slave.stats();
    std::fprintf(stderr,
                 "bridge: transfers %u  bad %u  lost %u  handshakes %u  batches %u (dup %u)  resets %u  "
                 "audio %u (fifo full %u)  midi %u  busy %u  bad msgs %u  backstops %u\n",
                 b.transfers, b.badFrames, b.lostFrames, b.handshakes, b.batches, b.duplicates, b.resets,
                 b.audioFrames, b.audioDropped, b.midiEvents, b.busy, b.badMessages, socket.backstops());
  }
  return 0;
}
