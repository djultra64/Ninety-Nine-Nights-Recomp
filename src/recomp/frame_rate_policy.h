#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string_view>
#include <utility>

namespace n3 {

// What the pacing mode is for this program. The player's program holds the
// original pacing whatever it was asked for: it has the 40 updates/s of the
// game, and an old launch option cannot remove them. The measurement host
// keeps the requested mode.
constexpr std::string_view EffectivePacingMode(bool player_host, std::string_view requested) {
  return player_host ? std::string_view("original") : requested;
}

// Set by the player's program before the guest runs.
inline std::atomic<bool> player_host_pacing{false};

// The engine's frame driver waits for its own deadline at the end of a frame only
// with its timer on and the frame not late: the bytes at +1 and +0 of its clock.
constexpr bool EngineDeadlineApplies(uint8_t late, uint8_t enabled) {
  return !late && enabled;
}

// The clock of the frame in progress, for the one present of that frame. Kept per
// thread: a present from anywhere else, or a second one, keeps its interval.
class FrameClockObservation {
 public:
  constexpr void Start(uint32_t clock) { clock_ = clock; }
  constexpr void End() { clock_ = 0; }
  constexpr uint32_t Take() { return std::exchange(clock_, 0u); }

 private:
  uint32_t clock_ = 0;
};

// The presents one thread asks for, in order. One may leave at once only after a
// run of steady frames, by when what queued behind a VBlank wait has reached the
// screen. The guest's swap waits for the swap before the last one, so at most two
// presents are queued; the guest asks for 40 a second and VBlank releases up to
// 60, one to spare every two frames, so four frames drain them. Eight leaves as
// much again for the time the GPU takes.
class SteadyFrames {
 public:
  static constexpr uint32_t kFrames = 8;

  // A present is asked for at `now`, in ticks. `clock` and `period` are those of
  // the engine's frame when its deadline paces it and the present would wait for
  // one VBlank; `clock` is 0 for any other present, which starts the run again, as
  // does a frame not 5/8 to 3/2 of a period after the one before, or on another
  // clock. Whether this present may leave at once.
  constexpr bool Request(uint64_t now, uint32_t clock, uint64_t period) {
    const uint64_t age = now - last_;
    const bool steady = clock != 0 && clock == clock_ && age >= period / 8 * 5 &&
                        age <= period / 2 * 3;
    last_ = now;
    clock_ = clock;
    if (!steady) {
      count_ = 0;
    } else if (count_ < kFrames) {
      ++count_;
    }
    return count_ == kFrames;
  }

  // The engine reaches the end of its frame and will wait for the deadline on
  // `clock`; 0 if it will not wait. Unless it waits on the clock the run counts
  // on, the present of this frame was not paced after all: the run starts again.
  constexpr void Wait(uint32_t clock) {
    if (clock != clock_) count_ = 0;
  }

 private:
  uint64_t last_ = 0;
  uint32_t clock_ = 0;
  uint32_t count_ = 0;
};

// What the engine loop is left to spin before the deadline, per platform.
#ifdef _WIN32
// A high-resolution timer of Windows 11 woke up to 1.9 ms late in 3200 sleeps with
// the CPU busy.
inline constexpr std::chrono::nanoseconds kDeadlineSpinMargin = std::chrono::milliseconds(2);
#else
// Not measured on Linux yet: the Windows value.
inline constexpr std::chrono::nanoseconds kDeadlineSpinMargin = std::chrono::milliseconds(2);
#endif

// How long to sleep before the engine spins out the rest of its wait, from its
// clock and deadline. Longer than 50 ms is no frame of the engine: left alone.
constexpr std::chrono::nanoseconds DeadlineSleep(uint64_t now, uint64_t deadline,
                                                 double ticks_per_second) {
  // Signed, as the engine compares them.
  const auto ticks = static_cast<int64_t>(deadline - now);
  if (ticks <= 0 || !(ticks_per_second > 0)) return {};
  const double seconds = static_cast<double>(ticks) / ticks_per_second;
  if (seconds > 0.05) return {};
  const std::chrono::nanoseconds left(static_cast<int64_t>(seconds * 1e9));
  return left > kDeadlineSpinMargin ? left - kDeadlineSpinMargin : std::chrono::nanoseconds{};
}

class FrameRatePolicy {
 public:
  static constexpr uint32_t kImmediateInterval = 0x80000000u;

  explicit constexpr FrameRatePolicy(std::string_view mode) : unlimited_(mode == "0") {}

  constexpr bool UseGuestPacing(bool movie_active) const {
    return !unlimited_ || movie_active;
  }

  // The interval of a present. A VBlank wait on top of the engine's deadline puts
  // its 25 ms frames on the 16.7 and 33.3 ms of a 60 Hz VBlank, so a frame the
  // deadline paces leaves at once. Elsewhere VBlank is what sets the speed, and
  // movies and those phases keep their interval.
  constexpr uint32_t GuestInterval(uint32_t interval, bool movie_active,
                                   bool deadline_paced) const {
    if (movie_active) return interval;
    if (unlimited_) return interval == 1 || interval == 2 ? kImmediateInterval : interval;
    return deadline_paced && interval == 1 ? kImmediateInterval : interval;
  }

 private:
  bool unlimited_;
};

}  // namespace n3
