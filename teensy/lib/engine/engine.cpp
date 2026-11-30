#include "engine.h"

#include <cmath>
#include <cstring>

namespace {
constexpr float kTwoPi = 6.28318530718f;

inline int16_t sat16(int32_t v) {
  if (v > 32767) return 32767;
  if (v < -32768) return -32768;
  return static_cast<int16_t>(v);
}
}  // namespace

void Engine::setSource(Source s) {
  if (s == Source::Stream && source_ != Source::Stream) buffering_ = true;
  source_ = s;
}

void Engine::setGain(float g) {
  if (g < 0.0f) g = 0.0f;
  if (g > 1.0f) g = 1.0f;
  gain_ = g;
  gainQ15_ = static_cast<int32_t>(g * 32768.0f);
}

void Engine::render(int16_t* l, int16_t* r) {
  if (synth_ && source_ != Source::Synth) synth_->idle();
  switch (source_) {
    case Source::Tone:
      renderTone(l, r);
      break;
    case Source::Stream:
      renderStream(l, r);
      break;
    case Source::Synth:
      if (synth_) {
        synth_->render(l, r);
        break;
      }
      [[fallthrough]];
    case Source::Silence:
    default:
      std::memset(l, 0, kBlock * sizeof(int16_t));
      std::memset(r, 0, kBlock * sizeof(int16_t));
      break;
  }
  applyGain(l, r);
  stats_.blocks++;
}

void Engine::renderTone(int16_t* l, int16_t* r) {
  const float inc = toneHz_ / static_cast<float>(kSampleRate);
  const float amp = toneAmp_ * 32767.0f;
  for (size_t i = 0; i < kBlock; ++i) {
    int16_t s = static_cast<int16_t>(amp * sinf(kTwoPi * phase_));
    l[i] = s;
    r[i] = s;
    phase_ += inc;
    if (phase_ >= 1.0f) phase_ -= 1.0f;
  }
}

void Engine::renderStream(int16_t* l, int16_t* r) {
  if (flush_.exchange(false, std::memory_order_acq_rel)) {
    fifo_.skip(fifo_.size());
    buffering_ = true;
  }
  size_t fill = fifo_.size();

  if (buffering_) {
    if (fill < kTargetFill) {
      std::memset(l, 0, kBlock * sizeof(int16_t));
      std::memset(r, 0, kBlock * sizeof(int16_t));
      return;
    }
    buffering_ = false;
  }

  if (fill < kBlock) {
    // Ran dry. Play silence and refill to the target before resuming.
    stats_.underruns++;
    buffering_ = true;
    std::memset(l, 0, kBlock * sizeof(int16_t));
    std::memset(r, 0, kBlock * sizeof(int16_t));
    return;
  }

  // Drift correction: at most one frame per block, only outside the band.
  size_t want = kBlock;
  if (fill > kTargetFill + kSlack) {
    fifo_.skip(1);
    stats_.dropped++;
  } else if (fill < kTargetFill - kSlack) {
    want = kBlock - 1;  // last frame gets repeated
    stats_.repeated++;
  }

  Frame frames[kBlock];
  fifo_.pop(frames, want);
  if (want < kBlock) frames[kBlock - 1] = frames[kBlock - 2];

  for (size_t i = 0; i < kBlock; ++i) {
    l[i] = frames[i].l;
    r[i] = frames[i].r;
  }
}

void Engine::applyGain(int16_t* l, int16_t* r) {
  if (gainQ15_ >= 32768) return;
  for (size_t i = 0; i < kBlock; ++i) {
    l[i] = sat16((static_cast<int32_t>(l[i]) * gainQ15_) >> 15);
    r[i] = sat16((static_cast<int32_t>(r[i]) * gainQ15_) >> 15);
  }
}
