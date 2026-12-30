#include "fps60/timeline.h"

#include <algorithm>
#include <limits>
#include <numeric>

namespace n3::fps60 {
namespace {

constexpr int64_t kStepNs = 25'000'000;
constexpr int64_t kStep = 3 * kStepNs;
constexpr int64_t kThreshold = kStep / 6 + 3'000'000;
constexpr int kCorrectionSteps = 40;
constexpr int64_t kCorrection = kStep / 3 / kCorrectionSteps;

constexpr int64_t Period(Rate rate) {
  switch (rate) {
    case Rate::Hz60: return 50'000'000;
    case Rate::Hz5994: return 50'050'000;
    case Rate::Hz120: return 25'000'000;
    case Rate::Hz11988: return 25'025'000;
  }
  return 0;
}

constexpr int Sign(int64_t value) { return (value > 0) - (value < 0); }

}  // namespace

Timeline::Timeline(Rate rate, int64_t margin_ns, Drift drift)
    : period_(Period(rate)), delay_ns_(kStepNs + std::clamp<int64_t>(margin_ns, 0, kStepNs)),
      follow_steps_(rate == Rate::Hz60 && drift == Drift::FollowSteps) {}

void Timeline::Reset() { anchored_ = false; }

Batch Timeline::Anchor(uint64_t epoch, uint64_t step, int64_t mark_ns, bool valid) {
  anchored_ = true;
  epoch_ = epoch;
  step_ = step;
  mark_ns_ = mark_ns;
  ordinal_ = 0;
  next_ = period_;
  error_ = 0;
  streak_ = remaining_ = 0;
  return {.restart = true, .valid = valid};
}

void Timeline::UpdateDrift() {
  if (remaining_) {
    remaining_ -= Sign(remaining_);
    return;
  }
  const int direction = (error_ > kThreshold) - (error_ < -kThreshold);
  if (direction != Sign(streak_)) streak_ = 0;
  streak_ += direction;
  if (streak_ == 8 || streak_ == -8) {
    remaining_ = direction * kCorrectionSteps;
    streak_ = 0;
  }
}

Batch Timeline::Observe(uint64_t epoch, uint64_t step, int64_t mark_ns) {
  if (!anchored_ || epoch != epoch_) return Anchor(epoch, step, mark_ns, period_ != 0);

  // Ordered timestamps can be farther apart than INT64_MAX. A valid delta
  // is less than one corrected interval plus two errors of less than 25 ms.
  const auto elapsed = static_cast<uint64_t>(mark_ns) - static_cast<uint64_t>(mark_ns_);
  if (!period_ || step <= step_ || step - step_ != 1 || mark_ns <= mark_ns_ ||
      elapsed >= 4 * kStepNs) {
    return Anchor(epoch, step, mark_ns, false);
  }

  const int64_t span = kStep + Sign(remaining_) * kCorrection;
  const int64_t error = error_ + 3 * static_cast<int64_t>(elapsed) - span;
  if (error <= -kStep || error >= kStep) return Anchor(epoch, step, mark_ns, false);

  Batch batch{.valid = true};
  // The single-interior 40 -> 60 path needs exactly three images per pair
  // of steps, including the exact second endpoint. Apply drift to the time
  // between outputs while keeping the phases locked to the guest steps.
  // The short correction changes one display interval by at most 139 us.
  const int64_t grid = follow_steps_ ? kStep : span;
  while (next_ <= grid) {
    // b(previous) = mark(previous) - error(previous). Round only the
    // exported timestamp, never the phase or the next grid instant.
    const int64_t ticks = (follow_steps_ ? (next_ * span + grid / 2) / grid : next_) - error_;
    const int64_t delta_ns = (ticks + Sign(ticks)) / 3;
    // The pose follows the anchor, and delta_ns > -25 ms, so the
    // deadline offset is positive even when the previous mark was late.
    const int64_t deadline_offset = delay_ns_ + delta_ns;
    if (batch.count == batch.turns.size() || ordinal_ == std::numeric_limits<uint64_t>::max() ||
        mark_ns_ > std::numeric_limits<int64_t>::max() - deadline_offset) {
      return Anchor(epoch, step, mark_ns, false);
    }
    const int64_t pose_ns = mark_ns_ + delta_ns;
    const int64_t divisor = std::gcd(next_, grid);
    batch.turns[batch.count++] = {++ordinal_, static_cast<uint64_t>(next_ / divisor),
                                  static_cast<uint64_t>(grid / divisor), pose_ns,
                                  pose_ns + delay_ns_};
    next_ += period_;
  }
  next_ -= grid;
  step_ = step;
  mark_ns_ = mark_ns;
  error_ = error;
  UpdateDrift();
  return batch;
}

}  // namespace n3::fps60
