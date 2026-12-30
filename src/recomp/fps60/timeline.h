#pragma once

#include <array>
#include <cstdint>

namespace n3::fps60 {

enum class Rate { Hz60, Hz5994, Hz120, Hz11988 };

struct Turn {
  uint64_t ordinal = 0;
  uint64_t numerator = 0;
  uint64_t denominator = 0;
  int64_t pose_ns = 0;
  int64_t deadline_ns = 0;

  constexpr bool exact() const { return numerator != 0 && numerator == denominator; }
};

struct Batch {
  // Only scheduled turns. A fallback K never consumes a slot.
  std::array<Turn, 4> turns{};
  uint32_t count = 0;
  bool restart = false;  // New anchor, including after a rejected interval.
  bool valid = false;
};

class Timeline {
 public:
  enum class Drift { FixedRate, FollowSteps };
  Timeline(Rate rate, int64_t margin_ns, Drift drift = Drift::FixedRate);
  Batch Observe(uint64_t epoch, uint64_t step, int64_t mark_ns);
  void Reset();

 private:
  Batch Anchor(uint64_t epoch, uint64_t step, int64_t mark_ns, bool valid);
  void UpdateDrift();

  int64_t period_;
  int64_t delay_ns_;
  bool follow_steps_;
  bool anchored_ = false;
  uint64_t epoch_ = 0;
  uint64_t step_ = 0;
  int64_t mark_ns_ = 0;
  uint64_t ordinal_ = 0;

  // In thirds of a nanosecond, relative to the last smoothed boundary.
  int64_t next_ = 0;   // Next grid instant, in (0, period_]. Nominal if following steps.
  int64_t error_ = 0;  // Last mark minus boundary.
  int streak_ = 0;
  int remaining_ = 0;  // Signed number of correction intervals left.
};

}  // namespace n3::fps60
