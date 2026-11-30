// Lock-free single-producer / single-consumer ring of stereo frames.
// Producer: the bridge (SPI on hardware, a file reader on host).
// Consumer: the audio engine, from the audio interrupt.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

struct Frame {
  int16_t l;
  int16_t r;
};

template <size_t N>
class FrameFifo {
  static_assert(N > 0 && (N & (N - 1)) == 0, "capacity must be a power of two");

 public:
  static constexpr size_t kCapacity = N;

  size_t size() const {
    return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire);
  }

  // Producer side. Returns how many frames fit; the rest are dropped.
  size_t push(const Frame* src, size_t n) {
    uint32_t h = head_.load(std::memory_order_relaxed);
    uint32_t t = tail_.load(std::memory_order_acquire);
    size_t space = N - (h - t);
    if (n > space) n = space;
    for (size_t i = 0; i < n; ++i) buf_[(h + i) & (N - 1)] = src[i];
    head_.store(h + n, std::memory_order_release);
    return n;
  }

  // Consumer side. Returns how many frames were read.
  size_t pop(Frame* dst, size_t n) {
    uint32_t t = tail_.load(std::memory_order_relaxed);
    uint32_t h = head_.load(std::memory_order_acquire);
    size_t avail = h - t;
    if (n > avail) n = avail;
    for (size_t i = 0; i < n; ++i) dst[i] = buf_[(t + i) & (N - 1)];
    tail_.store(t + n, std::memory_order_release);
    return n;
  }

  // Producer side: where the next pushed frame will go. Pass it to skipTo()
  // to discard everything pushed before this call, and nothing after.
  uint32_t mark() const { return head_.load(std::memory_order_relaxed); }

  // Consumer side. Discards frames up to a producer mark(). Frames pushed
  // after the mark stay. Returns how many were discarded.
  size_t skipTo(uint32_t mark) {
    uint32_t t = tail_.load(std::memory_order_relaxed);
    uint32_t h = head_.load(std::memory_order_acquire);
    size_t n = static_cast<uint32_t>(mark - t);
    if (n > h - t) return 0;  // already consumed past the mark
    tail_.store(t + static_cast<uint32_t>(n), std::memory_order_release);
    return n;
  }

  // Consumer side. Discards up to n frames.
  size_t skip(size_t n) {
    uint32_t t = tail_.load(std::memory_order_relaxed);
    uint32_t h = head_.load(std::memory_order_acquire);
    size_t avail = h - t;
    if (n > avail) n = avail;
    tail_.store(t + n, std::memory_order_release);
    return n;
  }

 private:
  Frame buf_[N];
  std::atomic<uint32_t> head_{0};
  std::atomic<uint32_t> tail_{0};
};
