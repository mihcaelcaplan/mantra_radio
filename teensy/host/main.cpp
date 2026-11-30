// Host build of the Teensy audio engine. See docs/host-simulation.md.
//
// Stands in for the hardware layer in src/main.cpp:
//   I2S output -> raw PCM on stdout (s16le, stereo, 44.1 kHz, 128-frame blocks)
//   SGTL5000   -> stub that logs volume() and applies it in software
//   Bridge     -> a WAV/raw file pushed into the engine fifo in bursts,
//                 optionally at a ppm clock offset to exercise drift handling
//
//   ./build/teensy_sim | ffplay -f s16le -ar 44100 -ch_layout stereo -nodisp -
//   ./build/teensy_sim --in song.wav --ppm 200 | ffplay ...
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "engine.h"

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

void usage() {
  std::fprintf(stderr,
               "usage: teensy_sim [options] > out.raw\n"
               "  --in FILE      stream source: WAV or raw (s16le stereo 44.1 kHz)\n"
               "  --ppm N        producer clock offset in ppm (default 0)\n"
               "  --tone HZ      tone source at HZ (default 440, used when no --in)\n"
               "  --volume V     codec volume 0..1 (default 0.5)\n"
               "  --seconds S    stop after S seconds (default: forever / end of input)\n"
               "  --fast         don't pace output in real time\n");
}

}  // namespace

int main(int argc, char** argv) {
  const char* inPath = nullptr;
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

  static Engine engine;  // static: the fifo is 64 KB
  SimCodec codec(engine);
  FileBridge bridge;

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
  } else {
    engine.setSource(Engine::Source::Tone);
    std::fprintf(stderr, "source: tone %.1f Hz\n", toneHz);
  }

  const double blockSec = double(Engine::kBlock) / Engine::kSampleRate;
  const uint64_t maxBlocks = seconds > 0 ? uint64_t(seconds / blockSec) : UINT64_MAX;
  auto start = std::chrono::steady_clock::now();

  int16_t l[Engine::kBlock], r[Engine::kBlock];
  int16_t out[Engine::kBlock * 2];

  for (uint64_t b = 0; b < maxBlocks; ++b) {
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
      std::this_thread::sleep_until(start + std::chrono::duration<double>((b + 1) * blockSec));
    }
  }
  std::fflush(stdout);

  const Engine::Stats& st = engine.stats();
  std::fprintf(stderr, "blocks %u  underruns %u  dropped %u  repeated %u  overflow %zu\n",
               st.blocks, st.underruns, st.dropped, st.repeated, bridge.overflow());
  return 0;
}
