// The CPU's timestamp counter: a clock that can be read in a few nanoseconds and
// that agrees between cores, so one process can stamp a packet and another can
// work out how long it took to arrive.
#pragma once

#include <x86intrin.h>

#include <chrono>
#include <cstdint>

namespace tsc {

// Waits for earlier instructions to finish, so work cannot leak past the reading.
inline std::uint64_t now() {
  unsigned aux;
  const std::uint64_t t = __rdtscp(&aux);
  _mm_lfence();
  return t;
}

// Ticks per nanosecond, measured against the system clock.
inline double ticks_per_ns() {
  static const double rate = [] {
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    const std::uint64_t c0 = now();
    while (clock::now() - t0 < std::chrono::milliseconds(50)) _mm_pause();
    const std::uint64_t c1 = now();
    const auto t1 = clock::now();
    return static_cast<double>(c1 - c0) / std::chrono::duration<double, std::nano>(t1 - t0).count();
  }();
  return rate;
}

}  // namespace tsc
