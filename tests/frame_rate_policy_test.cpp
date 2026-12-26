#include "frame_rate_policy.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <string_view>

int main() {
  constexpr std::array intervals{0u, 1u, 2u, 3u, 4u, 0x80000000u};
  for (std::string_view mode : {"original", "30", "60", "90", "120", ""}) {
    const n3::FrameRatePolicy policy(mode);
    for (unsigned interval : intervals) {
      if (!policy.UseGuestPacing(false) || policy.GuestInterval(interval, false, false) != interval) {
        std::fputs("Without the engine deadline only an explicit measurement setting may change "
                   "guest pacing\n",
                   stderr);
        return 1;
      }
      // The engine paces this frame: a VBlank wait on top of its deadline would
      // make 40 updates/s leave at 16.7 and 33.3 ms. Only one VBlank is dropped.
      if (policy.GuestInterval(interval, false, true) !=
          (interval == 1 ? n3::FrameRatePolicy::kImmediateInterval : interval)) {
        std::fputs("A frame paced by the engine deadline must not also wait for VBlank\n", stderr);
        return 1;
      }
      if (policy.GuestInterval(interval, true, true) != interval) {
        std::fputs("A movie keeps the original interval\n", stderr);
        return 1;
      }
    }
  }

  // The engine waits for its deadline at the end of a frame only with its timer
  // on and the frame not late.
  if (!n3::EngineDeadlineApplies(0, 1) || n3::EngineDeadlineApplies(1, 1) ||
      n3::EngineDeadlineApplies(0, 0) || n3::EngineDeadlineApplies(1, 0)) {
    std::fputs("Only an on-time frame with the engine timer on is paced by its deadline\n", stderr);
    return 1;
  }

  // What a frame says is for one present of that frame.
  n3::FrameClockObservation frame;
  if (frame.Take() != 0) {
    std::fputs("No frame has started\n", stderr);
    return 1;
  }
  frame.Start(0x1000);
  if (frame.Take() != 0x1000 || frame.Take() != 0) {
    std::fputs("A second present of one frame keeps the original interval\n", stderr);
    return 1;
  }
  frame.Start(0x1000);
  frame.End();
  if (frame.Take() != 0) {
    std::fputs("A present outside the frame keeps the original interval\n", stderr);
    return 1;
  }

  const n3::FrameRatePolicy unlimited("0");
  if (unlimited.UseGuestPacing(false) || !unlimited.UseGuestPacing(true)) {
    std::fputs("Unlimited mode must bypass the engine wait only outside movies\n", stderr);
    return 1;
  }
  constexpr std::array expected{0u, 0x80000000u, 0x80000000u, 3u, 4u, 0x80000000u};
  for (std::size_t i = 0; i < intervals.size(); ++i) {
    if (unlimited.GuestInterval(intervals[i], false, false) != expected[i] ||
        unlimited.GuestInterval(intervals[i], false, true) != expected[i] ||
        unlimited.GuestInterval(intervals[i], true, false) != intervals[i] ||
        unlimited.GuestInterval(intervals[i], true, true) != intervals[i]) {
      std::fputs("Unlimited mode must bypass the gameplay VBlank intervals only\n", stderr);
      return 1;
    }
  }

  // The player's program keeps the original pacing whatever it is asked for; the
  // measurement host keeps the request.
  for (std::string_view asked : {"0", "original", "", "30", "something"}) {
    const n3::FrameRatePolicy player(n3::EffectivePacingMode(true, asked));
    for (unsigned interval : intervals) {
      if (!player.UseGuestPacing(false) ||
          player.GuestInterval(interval, false, false) != interval) {
        std::fputs("The player's program must keep the original pacing\n", stderr);
        return 1;
      }
    }
  }
  const n3::FrameRatePolicy development(n3::EffectivePacingMode(false, "0"));
  if (development.UseGuestPacing(false) ||
      n3::FrameRatePolicy(n3::EffectivePacingMode(false, "original")).UseGuestPacing(false) ==
          false) {
    std::fputs("The measurement host must keep the requested mode\n", stderr);
    return 1;
  }
  if (n3::player_host_pacing.load()) {
    std::fputs("Nothing locks the pacing until the player's program asks\n", stderr);
    return 1;
  }

  // A present may leave at once only after eight steady frames in a row: paced by
  // the engine deadline, on the same clock, a period apart, give or take.
  constexpr uint64_t kPeriod = 1'250'000;  // 25 ms
  constexpr uint32_t kClock = 0x1000;
  uint64_t now = 100 * kPeriod;
  n3::SteadyFrames run;
  const auto ask = [&](uint64_t age, uint32_t clock = kClock) {
    now += age;
    return run.Request(now, clock, kPeriod);
  };
  // How many steady frames keep the VBlank wait before one leaves at once.
  const auto waiting = [&] {
    int frames = 0;
    while (frames < 100 && !ask(kPeriod)) ++frames;
    return frames;
  };
  if (waiting() != 8 || !ask(kPeriod) || !ask(kPeriod)) {
    std::fputs("Eight steady frames go by, and then every one leaves at once\n", stderr);
    return 1;
  }
  if (!ask(kPeriod / 8 * 5) || !ask(kPeriod / 2 * 3)) {
    std::fputs("From 5/8 to 3/2 of a period a frame is on time\n", stderr);
    return 1;
  }
  if (ask(kPeriod / 8 * 5 - 1) || waiting() != 7) {
    std::fputs("A frame right after another one starts the run again\n", stderr);
    return 1;
  }
  if (ask(kPeriod / 2 * 3 + 1) || waiting() != 7) {
    std::fputs("A hitch starts the run again\n", stderr);
    return 1;
  }
  if (ask(kPeriod, 0) || waiting() != 8) {
    std::fputs("A present the deadline does not pace starts the run again\n", stderr);
    return 1;
  }
  if (ask(kPeriod, kClock + 64)) {
    std::fputs("Another clock starts the run again\n", stderr);
    return 1;
  }
  waiting();
  // At the end of a frame the engine waits on the run's clock, or the present of
  // that frame was not paced.
  run.Wait(kClock);
  if (!ask(kPeriod)) {
    std::fputs("A wait on the clock of the run keeps it\n", stderr);
    return 1;
  }
  for (const uint32_t wait : {0u, kClock + 64}) {
    run.Wait(wait);
    // The next request is already the first steady one: six more, then at once.
    if (ask(kPeriod) || waiting() != 6) {
      std::fputs("A frame the engine does not wait for on that clock starts the run again\n",
                 stderr);
      return 1;
    }
  }
  // A game late every few frames never leaves at once: it stays as it was.
  for (int every = 2; every <= 9; ++every) {
    for (int i = 0; i < 100; ++i) {
      if (ask(kPeriod, i % every ? kClock : 0)) {
        std::fputs("Frequent late frames must keep every VBlank wait\n", stderr);
        return 1;
      }
    }
  }

  // The engine spins until its deadline; the host sleeps all but the last part.
  using namespace std::chrono_literals;
  constexpr double kGuestRate = 50'000'000.0;  // ticks per host second
  constexpr auto sleep = [](uint64_t now, uint64_t deadline) {
    return n3::DeadlineSleep(now, deadline, kGuestRate);
  };
  if (sleep(1000, 1000 + 1'250'000) != 25ms - n3::kDeadlineSpinMargin ||
      sleep(1000, 1000 + 250'000) != 5ms - n3::kDeadlineSpinMargin) {
    std::fputs("All but the margin of the wait is slept\n", stderr);
    return 1;
  }
  if (sleep(1000, 1000) != 0ns || sleep(2000, 1000) != 0ns || sleep(1000, 1000 + 50'000) != 0ns ||
      sleep(1000, 1000 + 100'000) != 0ns) {
    std::fputs("A passed or nearly reached deadline is left to the engine loop\n", stderr);
    return 1;
  }
  // Longer than any frame of the engine: the clock or the deadline is not what
  // this expects, so nothing is slept.
  if (sleep(1000, 1000 + 2'500'001) != 0ns || sleep(0, ~0ull >> 1) != 0ns ||
      sleep(1ull << 63, 0) != 0ns || n3::DeadlineSleep(0, 1'250'000, 0.0) != 0ns) {
    std::fputs("An absurd wait is never slept\n", stderr);
    return 1;
  }
  return 0;
}
