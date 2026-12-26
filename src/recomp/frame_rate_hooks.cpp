#include "frame_rate_hooks.h"
#include "frame_rate_policy.h"
#include "generated/default/n3_recomp_init.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <ctime>
#endif

#include <rex/chrono.h>
#include <rex/kernel/memory_view.h>
#include <rex/kernel/title_runtime.h>
#include <rex/ppc/context.h>
#include <rex/setting.h>

namespace {

class Settings final : public rex::SettingOwner {
 public:
  Settings() : SettingOwner("n3") {}
  REX_SETTING(std::string, frame_rate, "original",
              "Original pacing or 0 for uncapped measurement (gameplay runs faster)",
              rex::Allowed("original", "0"), rex::kInitOnly, rex::kDebugOnly);
};

Settings& N3Settings() {
  static Settings settings;
  return settings;
}

const n3::FrameRatePolicy& Policy() {
  // First used when the guest runs, after the player's program has chosen.
  static const n3::FrameRatePolicy policy(
      n3::EffectivePacingMode(n3::player_host_pacing.load(), N3Settings().frame_rate.Get()));
  return policy;
}

std::mutex movie_mutex;
std::unordered_set<uint32_t> movie_handles;
std::atomic<bool> movie_active{false};
thread_local n3::FrameClockObservation frame_clock;
// Per thread too: only a thread's own requests say whether it runs steadily.
thread_local n3::SteadyFrames steady_frames;

// How long to sleep for a deadline, by the guest clock as it is now.
std::chrono::nanoseconds SleepLeft(uint64_t deadline) {
  const auto ticks_per_second = static_cast<double>(rex::Clock::GetGuestTickFrequency()) *
                                rex::Clock::GetGuestTimeScalar();
  return n3::DeadlineSleep(rex::Clock::QueryGuestTickCount(), deadline, ticks_per_second);
}

// Waking early only leaves more to the engine loop; waking late misses the frame.
void SleepUntilNear(uint64_t deadline) {
#ifdef _WIN32
  // Sleep and the ordinary timers wake on the system tick, up to 15.6 ms late.
  // Without a high-resolution timer the engine loop keeps the whole wait.
  static thread_local const struct Timer {
    HANDLE handle = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    ~Timer() {
      if (handle) CloseHandle(handle);
    }
  } timer;
  if (!timer.handle) return;
  const auto duration = SleepLeft(deadline);
  if (duration.count() <= 0) return;
  // Windows has no absolute wait on a monotonic clock: relative, set at once.
  LARGE_INTEGER due;
  due.QuadPart = -(duration.count() / 100);  // in 100 ns
  if (SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE)) {
    // The timeout only bounds a timer that does not signal.
    const auto whole = std::chrono::ceil<std::chrono::milliseconds>(duration).count();
    WaitForSingleObject(timer.handle, static_cast<DWORD>(whole + 2));
  }
#else
  // The host time is read first: being preempted before the guest clock is read
  // can only make the wake earlier.
  timespec target;
  if (clock_gettime(CLOCK_MONOTONIC, &target) != 0) return;
  const auto duration = SleepLeft(deadline);
  if (duration.count() <= 0) return;
  target.tv_nsec += static_cast<long>(duration.count());  // at most 50 ms
  if (target.tv_nsec >= 1'000'000'000) {
    target.tv_nsec -= 1'000'000'000;
    ++target.tv_sec;
  }
  while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &target, nullptr) == EINTR) {
  }
#endif
}

// A field of the guest, nothing when its page's protection does not let the title
// read it. The SDK does not check that the page is committed, so this is not a
// full guarantee against a fault.
template <typename T>
std::optional<T> Read(uint32_t address) {
  const auto* memory = REX_GUEST_MEMORY();
  if (!memory) return std::nullopt;
  return memory->GetView().template TryLoad<T>(address);
}

// Whether the engine's wait on `clock` will hold the frame to its deadline: the
// same two bytes the wait reads.
bool DeadlinePaced(uint32_t clock) {
  const auto late = Read<rex::u8>(clock);
  const auto enabled = Read<rex::u8>(clock + 1);
  return late && enabled && n3::EngineDeadlineApplies(*late, *enabled);
}

}  // namespace

rex::SettingOwner& n3::recomp::FrameRateSettings() { return N3Settings(); }

bool n3::recomp::MovieOpen() { return movie_active.load(std::memory_order_acquire); }

void n3::recomp::ResetTitleState() {
  const std::scoped_lock lock(movie_mutex);
  movie_handles.clear();
  movie_active.store(false, std::memory_order_release);
}

// The engine wait is about to spin on its clock until the deadline (r3).
void N3SleepBeforeDeadline(PPCRegister& deadline) {
  SleepUntilNear(deadline.u64);
}

// The frame driver has just set this frame's deadline; r31 is its clock.
void N3ObserveFrameClock(PPCRegister& clock) {
  frame_clock.Start(clock.u32);
}

// Called at the original engine wait, after rendering and before its epilogue.
// The wait takes its clock from 8(r26) again.
bool N3SkipFrameWait(PPCRegister& clocks) {
  frame_clock.End();
  const uint32_t clock = Read<rex::u32>(clocks.u32 + 8).value_or(0);
  steady_frames.Wait(DeadlinePaced(clock) ? clock : 0);
  return !Policy().UseGuestPacing(movie_active.load(std::memory_order_acquire));
}

// Override the scratch register only, preserving device state and other readers.
// The guest's swap routine holds its device in r31.
void N3SelectPresentInterval(PPCRegister& interval, PPCRegister& device) {
  // With no previous swap the guest sends no VBlank wait, whatever the interval.
  const bool has_previous = Read<rex::u32>(device.u32 + 13992).value_or(0) != 0;
  const bool movie = movie_active.load(std::memory_order_acquire);

  uint32_t paced_clock = 0;
  uint64_t period = 0;
  // Only the frame's present that would wait for one VBlank uses the observation.
  if (interval.u32 == 1 && !movie && has_previous) {
    if (const uint32_t clock = frame_clock.Take(); DeadlinePaced(clock)) {
      // The period of the engine's frame on that clock.
      if (const auto field = Read<rex::u64>(clock + 40)) {
        paced_clock = clock;
        period = *field;
      }
    }
  }
  const bool at_once =
      steady_frames.Request(rex::Clock::QueryGuestTickCount(), paced_clock, period);
  interval.u32 = Policy().GuestInterval(interval.u32, movie, at_once);
}

extern "C" void sub_8258B6C8(PPCContext& ctx, uint8_t* base) {
  __imp__sub_8258B6C8(ctx, base);
  if (ctx.r3.u32) {
    const std::scoped_lock lock(movie_mutex);
    movie_handles.insert(ctx.r3.u32);
    movie_active.store(true, std::memory_order_release);
  }
}

extern "C" void sub_8258D160(PPCContext& ctx, uint8_t* base) {
  const auto handle = ctx.r3.u32;
  __imp__sub_8258D160(ctx, base);
  if (handle) {
    const std::scoped_lock lock(movie_mutex);
    movie_handles.erase(handle);
    movie_active.store(!movie_handles.empty(), std::memory_order_release);
  }
}
