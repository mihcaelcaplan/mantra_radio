// Lock-free single-producer / single-consumer queue of MIDI events (or any
// trivially copyable T, e.g. SynthSource's setting changes).
//
// Producer: the main loop (USB MIDI, bridge). Consumer: the audio callback,
// which drains it at the start of each block. If USB and the bridge are ever
// read from different contexts (e.g. the bridge from an interrupt), give each
// its own queue: one queue must have exactly one producer.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "midi_event.h"

namespace midi {

template <size_t N, typename T = Event>
class EventQueue {
  static_assert(N > 0 && (N & (N - 1)) == 0, "capacity must be a power of two");

 public:
  static constexpr size_t kCapacity = N;

  // Producer side. False if full (event dropped).
  bool push(const T& e) {
    uint32_t h = head_.load(std::memory_order_relaxed);
    uint32_t t = tail_.load(std::memory_order_acquire);
    if (h - t >= N) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    buf_[h & (N - 1)] = e;
    head_.store(h + 1, std::memory_order_release);
    return true;
  }

  // Consumer side. False if empty.
  bool pop(T& e) {
    uint32_t t = tail_.load(std::memory_order_relaxed);
    uint32_t h = head_.load(std::memory_order_acquire);
    if (h == t) return false;
    e = buf_[t & (N - 1)];
    tail_.store(t + 1, std::memory_order_release);
    return true;
  }

  size_t size() const {
    return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire);
  }
  uint32_t dropped() const { return dropped_.load(std::memory_order_relaxed); }

 private:
  T buf_[N];
  std::atomic<uint32_t> head_{0};
  std::atomic<uint32_t> tail_{0};
  std::atomic<uint32_t> dropped_{0};
};

}  // namespace midi
