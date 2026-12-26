#include "settings/display_trial.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstdint>
#include <vector>

using namespace n3::settings;

struct FakeDisplay final : DisplayBackend {
  Resolution active{1280, 720};
  Resolution stored{1280, 720};
  std::vector<Resolution> calls;
  bool fail_target = false;
  bool fail_restore = false;
  int fail_saves_remaining = 0;
  bool mutate_on_save_failure = false;

  bool Supports(Resolution resolution) const override {
    return resolution == Resolution{1280, 720} || resolution == Resolution{1920, 1080};
  }

  bool Apply(Resolution resolution) override {
    calls.push_back(resolution);
    if ((resolution == Resolution{1920, 1080} && fail_target) ||
        (resolution == Resolution{1280, 720} && fail_restore)) return false;
    active = resolution;
    return true;
  }

  bool Save(Resolution resolution) override {
    if (fail_saves_remaining > 0) {
      --fail_saves_remaining;
      if (mutate_on_save_failure) stored = resolution;
      return false;
    }
    stored = resolution;
    return true;
  }
};

int main() {
  const Resolution old{1280, 720};
  const Resolution candidate{1920, 1080};
  {
    FakeDisplay display;
    DisplayTrial trial(display, old);
    assert(!trial.Begin({800, 600}, 0));
    assert(display.calls.empty());
    assert(trial.State() == TrialState::Idle);
  }
  {
    FakeDisplay display;
    DisplayTrial trial(display, old);
    assert(trial.Begin(candidate, 1000));
    assert(trial.State() == TrialState::AwaitingConfirmation);
    assert(display.active == candidate && display.stored == old);
    assert(!trial.Begin(old, 1001));
    assert(trial.Keep(1001));
    assert(display.stored == candidate && trial.Current() == candidate);
    assert(trial.State() == TrialState::Idle);
  }
  {
    FakeDisplay display;
    DisplayTrial trial(display, old);
    assert(trial.Begin(candidate, 1000));
    trial.Tick(15999);
    assert(trial.State() == TrialState::AwaitingConfirmation);
    trial.Tick(16000);
    assert(trial.State() == TrialState::Idle);
    assert(display.active == old && display.stored == old);
  }
  {
    FakeDisplay display;
    DisplayTrial trial(display, old);
    assert(trial.Begin(candidate, 1000));
    display.fail_saves_remaining = 1;
    display.mutate_on_save_failure = true;
    assert(!trial.Keep(1001));
    assert(trial.State() == TrialState::AwaitingConfirmation);
    assert(display.stored == old);
    assert(trial.Revert());
    assert(display.active == old && display.stored == old);
  }
  {
    FakeDisplay display;
    display.fail_target = true;
    DisplayTrial trial(display, old);
    assert(!trial.Begin(candidate, 1000));
    assert(display.calls.size() == 2 && display.calls.back() == old);
    assert(trial.State() == TrialState::Idle);
  }
  {
    FakeDisplay display;
    DisplayTrial trial(display, old);
    assert(trial.Begin(candidate, 1000));
    // A late confirmation must not race ahead of the expiry check.
    assert(!trial.Keep(16000));
    assert(trial.State() == TrialState::Idle);
    assert(display.active == old && display.stored == old);
  }
  {
    FakeDisplay display;
    DisplayTrial trial(display, old);
    assert(trial.Begin(candidate, 1000));
    display.fail_restore = true;
    assert(!trial.Revert());
    assert(trial.State() == TrialState::RestoreFailed);
    assert(display.stored == old);
    display.fail_restore = false;
    trial.Tick(2000);
    assert(display.active == old && trial.State() == TrialState::Idle);
  }
  {
    FakeDisplay display;
    DisplayTrial trial(display, old);
    assert(trial.Begin(candidate, 1000));
    display.fail_saves_remaining = 2;
    display.mutate_on_save_failure = true;
    assert(!trial.Keep(1001));
    assert(trial.State() == TrialState::RestoreFailed);
    trial.Tick(1002);
    assert(display.active == old && display.stored == old);
    assert(trial.State() == TrialState::Idle);
  }
}
