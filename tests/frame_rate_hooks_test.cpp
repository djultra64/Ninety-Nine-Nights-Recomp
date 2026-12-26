// The hook file itself, built against stand-ins for the SDK headers it uses: what
// the recompiled game calls must observe the frame, count its steady run and
// really sleep.
#include <chrono>
#include <cstdio>
#include <thread>

#include <rex/chrono.h>
#include <rex/kernel/title_runtime.h>
#include <rex/ppc/context.h>

void N3SleepBeforeDeadline(PPCRegister& deadline);
void N3ObserveFrameClock(PPCRegister& clock);
bool N3SkipFrameWait(PPCRegister& clocks);
void N3SelectPresentInterval(PPCRegister& interval, PPCRegister& device);
extern "C" void sub_8258B6C8(PPCContext&, uint8_t*);
extern "C" void sub_8258D160(PPCContext&, uint8_t*);
extern "C" void __imp__sub_8258B6C8(PPCContext& ctx, uint8_t*) { ctx.r3.u32 = 7; }
extern "C" void __imp__sub_8258D160(PPCContext&, uint8_t*) {}

namespace {

constexpr uint32_t kClock = 0x100;
constexpr uint32_t kDevice = 0x200;
constexpr uint32_t kEngine = 0x300;  // the frame driver's r26
constexpr uint32_t kOtherClock = 0x400;
constexpr uint32_t kUnreadable = 0x10;
constexpr uint32_t kImmediate = 0x80000000u;
constexpr uint64_t kMs = 50'000;  // guest ticks

uint8_t* Guest(uint32_t address) { return &rex::kernel::fake_guest_memory.at(address); }

void Store(uint32_t address, uint64_t value, int size) {
  for (int i = 0; i < size; ++i) {
    Guest(address)[i] = static_cast<uint8_t>(value >> (8 * (size - 1 - i)));
  }
}

void At(uint64_t ms) { rex::fake_guest_ticks = ms * kMs; }

void Clock(bool late, bool enabled) {
  Store(kClock, late, 1);
  Store(kClock + 1, enabled, 1);
  Store(kClock + 40, 25 * kMs, 8);
}

void StartFrame(bool late = false) {
  Clock(late, true);
  Store(kEngine + 8, kClock, 4);
  PPCRegister clock{};
  clock.u32 = kClock;
  N3ObserveFrameClock(clock);
}

uint32_t Present(uint32_t requested, bool previous_swap = true) {
  Store(kDevice + 13992, previous_swap ? 0x1234 : 0, 4);
  PPCRegister interval{}, device{};
  interval.u32 = requested;
  device.u32 = kDevice;
  N3SelectPresentInterval(interval, device);
  return interval.u32;
}

// The engine reaches its wait at the end of a frame.
void Wait() {
  PPCRegister clocks{};
  clocks.u32 = kEngine;
  N3SkipFrameWait(clocks);
}

int failures = 0;

void Expect(bool held, const char* what) {
  if (!held) {
    std::fprintf(stderr, "%s\n", what);
    ++failures;
  }
}

uint64_t now_ms = 1000;

// One frame of the engine, `after` ms from the one before: its interval.
uint32_t Frame(uint64_t after = 25, bool late = false) {
  now_ms += after;
  At(now_ms);
  StartFrame(late);
  const uint32_t interval = Present(1);
  Wait();
  return interval;
}

// How many steady frames keep the VBlank wait before one leaves at once.
int FramesUntilAtOnce() {
  int frames = 0;
  while (frames < 100 && Frame() != kImmediate) ++frames;
  return frames;
}
double SleepMilliseconds(uint64_t ticks_ahead) {
  PPCRegister deadline{};
  deadline.u64 = rex::fake_guest_ticks + ticks_ahead;
  const auto start = std::chrono::steady_clock::now();
  N3SleepBeforeDeadline(deadline);
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
      .count();
}

}  // namespace

int main() {
  Expect(FramesUntilAtOnce() == 8, "Eight steady frames go by before one leaves at once");
  Expect(Frame() == kImmediate && Frame() == kImmediate, "A steady run leaves at once");

  // The guest's swap blocks on another thread, and that one presents meanwhile.
  std::thread other([] { Present(1); });
  other.join();
  Expect(Frame() == kImmediate, "Another thread's present does not touch this run");

  // A leaves at once in the steady run and the guest sends B out at once behind
  // it. A reaching the screen says nothing about B: C must wait.
  StartFrame();
  now_ms += 25;
  At(now_ms);
  Expect(Present(1) == kImmediate, "Frame A of the steady run");
  now_ms += 8;
  At(now_ms);
  Expect(Present(kImmediate) == kImmediate, "B, the guest's own immediate present");
  Wait();
  Expect(Frame(17) == 1, "C keeps its VBlank wait");
  Expect(FramesUntilAtOnce() == 7, "and the run starts again from there");

  // Options closing: a long frame, then two at once, then the game's own pace.
  Expect(Frame(80, true) == 1, "The late frame after a hitch keeps its interval");
  Expect(Frame(4) == 1 && Frame(17) == 1, "Catch-up frames keep their VBlank wait");
  Expect(FramesUntilAtOnce() == 6, "The 17 ms one is already the first steady frame");

  // A mission load: the guest itself sends late frames out at once.
  now_ms += 70;
  At(now_ms);
  Expect(Present(kImmediate) == kImmediate, "The guest's late frame keeps its interval");
  Expect(FramesUntilAtOnce() == 8, "Then the run starts from nothing");

  // However the VBlanks fall, a queue that the guest asks for steadily comes back:
  // nothing but the requests counts. 400 frames, jittered as in combat.
  int at_once = 0;
  Expect(Frame(80) == 1, "A hitch");
  for (int i = 0; i < 400; ++i) at_once += Frame(i % 2 ? 23 : 27) == kImmediate;
  Expect(at_once == 400 - 7, "A steady stream recovers and stays recovered");

  // A second present of a frame, and one after the engine wait, are not frames.
  StartFrame();
  now_ms += 25;
  At(now_ms);
  Expect(Present(1) == kImmediate && Present(1) == 1,
         "A second present of the frame keeps its interval");
  Wait();
  FramesUntilAtOnce();
  Expect(Present(1) == 1, "A present after the engine wait keeps its interval");

  // Only a present that would wait for one VBlank is the frame's present.
  FramesUntilAtOnce();
  StartFrame();
  now_ms += 25;
  At(now_ms);
  Expect(Present(2) == 2, "A two-VBlank present keeps its interval");
  Wait();
  Expect(Frame() == 1, "and starts the run again");

  // With no previous swap the guest sends no wait: nothing was paced.
  FramesUntilAtOnce();
  StartFrame();
  now_ms += 25;
  At(now_ms);
  Expect(Present(1, false) == 1, "A present with no previous swap keeps its interval");
  Wait();
  Expect(Frame() == 1, "and starts the run again too");

  // A clock switched off before the present.
  FramesUntilAtOnce();
  StartFrame();
  Clock(false, false);
  now_ms += 25;
  At(now_ms);
  Expect(Present(1) == 1, "Without the engine timer the frame waits for VBlank");
  Wait();

  // The present has left at once and then the engine drops the deadline: that
  // frame was not paced, so the next one, a period later on the same clock, waits.
  const auto cancelled = [](void (*cancel)(), const char* what) {
    FramesUntilAtOnce();
    StartFrame();
    now_ms += 25;
    At(now_ms);
    Expect(Present(1) == kImmediate, "A paced frame before its deadline is dropped");
    cancel();
    Wait();
    Expect(Frame() == 1, what);
  };
  cancelled([] { Clock(false, false); }, "A timer switched off after the present");
  cancelled([] { Clock(true, true); }, "A frame marked late after the present");
  cancelled(
      [] {
        Store(kOtherClock + 1, 1, 1);  // on time, and not the frame's clock
        Store(kEngine + 8, kOtherClock, 4);
      },
      "A clock replaced after the present");

  // A pointer the guest could not follow reads as nothing paced, not as a fault.
  cancelled([] { Store(kEngine + 8, kUnreadable, 4); }, "An unreadable clock after the present");
  FramesUntilAtOnce();
  PPCRegister nowhere{};
  N3SkipFrameWait(nowhere);
  Expect(Frame() == 1, "A wait with no engine clock starts the run again");
  StartFrame();
  now_ms += 25;
  At(now_ms);
  PPCRegister interval{}, no_device{};
  interval.u32 = 1;
  N3SelectPresentInterval(interval, no_device);
  Expect(interval.u32 == 1, "A present with no device keeps its interval");
  Wait();

  FramesUntilAtOnce();
  PPCContext movie{};
  sub_8258B6C8(movie, nullptr);
  Expect(Frame() == 1, "A movie keeps its interval");
  sub_8258D160(movie, nullptr);
  Expect(FramesUntilAtOnce() == 8, "After the movie the run starts again");

  // The deadline is compared with the clock as it is when the hook sleeps.
  const double slept = SleepMilliseconds(30 * kMs);
  Expect(slept >= 20 && slept < 200, "Most of a 30 ms wait is slept");
  Expect(SleepMilliseconds(1 * kMs) < 15, "Less than the margin is not slept");
  Expect(SleepMilliseconds(1000 * kMs) < 15, "An absurd wait is not slept");
  return failures ? 1 : 0;
}
