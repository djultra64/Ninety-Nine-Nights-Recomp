// Stand-in for the SDK header in frame_rate_hooks_test.cpp.
#pragma once

#include <cstdint>

namespace rex {

inline uint64_t fake_guest_ticks = 0;  // 50 MHz

struct Clock {
  static uint64_t QueryGuestTickCount() { return fake_guest_ticks; }
  static uint64_t GetGuestTickFrequency() { return 50'000'000; }
  static double GetGuestTimeScalar() { return 1.0; }
};

}  // namespace rex
