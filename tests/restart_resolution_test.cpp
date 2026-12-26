#include "settings/restart_resolution.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <optional>

using namespace n3::settings;

class FakeJournal final : public RestartJournal {
 public:
  Resolution stable{1280, 720};
  std::optional<ResolutionPending> pending;
  bool fail_write = false;
  bool fail_stable = false;
  bool fail_clear = false;
  bool corrupt = false;

  JournalRead Load() override {
    if (corrupt) return {JournalStatus::Corrupt, std::nullopt};
    return {pending ? JournalStatus::Present : JournalStatus::Empty, pending};
  }
  bool Write(const ResolutionPending& value) override {
    if (fail_write) return false;
    pending = value;
    return true;
  }
  bool SaveStable(Resolution value) override {
    if (fail_stable) return false;
    stable = value;
    return true;
  }
  bool Clear() override {
    if (fail_clear) return false;
    pending.reset();
    return true;
  }
  bool Supports(Resolution value) const override {
    return value == Resolution{1280, 720} || value == Resolution{1920, 1080};
  }
};

int main() {
  const Resolution old{1280, 720};
  const Resolution candidate{1920, 1080};
  {
    FakeJournal storage;
    RestartResolutionTrial test(storage);
    assert(!test.Prepare(old, {800, 600}));
    assert(!storage.pending);
    assert(test.Prepare(old, candidate));
    assert(!test.Prepare(old, candidate));
    assert(storage.stable == old);
    auto boot = test.OnBoot(old, 1000);
    assert(boot.resolution == candidate && boot.needs_confirmation && boot.ok);
    assert(storage.stable == old && storage.pending->phase == PendingPhase::Testing);
    const auto repeated_boot = test.OnBoot(old, 1001);
    assert(!repeated_boot.ok && storage.pending->phase == PendingPhase::Testing);
    assert(!test.Confirm(1001));  // The native confirmation is not visible yet.
    test.Tick(21000);            // Loading must not consume the 15 s confirmation.
    assert(storage.pending);
    assert(test.BeginConfirmation(21000));
    assert(test.Confirm(35999));
    assert(storage.stable == candidate && !storage.pending);
  }
  {
    FakeJournal storage;
    RestartResolutionTrial first(storage);
    assert(first.Prepare(old, candidate));
    assert(first.OnBoot(old, 1000).needs_confirmation);
    // A process crash leaves the journal in Testing. The next process reverts.
    RestartResolutionTrial restarted(storage);
    auto boot = restarted.OnBoot(old, 0);
    assert(boot.ok && boot.resolution == old && !boot.needs_confirmation);
    assert(storage.stable == old && !storage.pending);
  }
  {
    FakeJournal storage;
    RestartResolutionTrial test(storage);
    assert(test.Prepare(old, candidate));
    assert(test.OnBoot(old, 1000).needs_confirmation);
    assert(test.BeginConfirmation(21000));
    assert(!test.Confirm(36000));
    assert(test.RestartRequired());
    assert(storage.stable == old && !storage.pending);
  }
  {
    FakeJournal storage;
    RestartResolutionTrial test(storage);
    assert(test.Prepare(old, candidate));
    storage.fail_write = true;
    auto boot = test.OnBoot(old, 0);
    assert(!boot.ok && boot.resolution == old && !boot.needs_confirmation);
    assert(storage.stable == old && storage.pending->phase == PendingPhase::Prepared);
  }
  {
    FakeJournal storage;
    RestartResolutionTrial test(storage);
    assert(test.Prepare(old, candidate));
    assert(test.OnBoot(old, 0).needs_confirmation);
    assert(test.BeginConfirmation(0));
    storage.fail_stable = true;
    assert(!test.Confirm(10));
    assert(storage.pending->phase == PendingPhase::Confirmed);
    storage.fail_stable = false;
    RestartResolutionTrial restarted(storage);
    auto boot = restarted.OnBoot(old, 0);
    assert(boot.ok && boot.resolution == candidate && !storage.pending);
    assert(storage.stable == candidate);
  }
  {
    FakeJournal storage;
    RestartResolutionTrial test(storage);
    assert(test.Prepare(old, candidate));
    assert(test.OnBoot(old, 1000).needs_confirmation);
    test.Tick(120999);
    assert(storage.pending);
    test.Tick(121000);  // Startup never exposed confirmation: restore safely.
    assert(test.RestartRequired() && !storage.pending && storage.stable == old);
  }
  {
    FakeJournal storage;
    storage.corrupt = true;
    RestartResolutionTrial test(storage);
    auto boot = test.OnBoot(old, 0);
    assert(!boot.ok && boot.resolution == old && !boot.needs_confirmation);
    assert(!test.Prepare(old, candidate));
  }
}
