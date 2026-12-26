#include "settings/display_trial.h"

namespace n3::settings {

DisplayTrial::DisplayTrial(DisplayBackend& backend, Resolution current)
    : backend_(backend), current_(current), candidate_(current) {}

bool DisplayTrial::Begin(Resolution candidate, std::uint64_t now_ms) {
  if (state_ != TrialState::Idle || candidate == current_ ||
      !backend_.Supports(candidate)) return false;
  candidate_ = candidate;
  if (!backend_.Apply(candidate_)) {
    if (!backend_.Apply(current_)) state_ = TrialState::RestoreFailed;
    return false;
  }
  start_ms_ = now_ms;
  state_ = TrialState::AwaitingConfirmation;
  return true;
}

bool DisplayTrial::Keep(std::uint64_t now_ms) {
  Tick(now_ms);
  if (state_ != TrialState::AwaitingConfirmation) return false;
  if (!backend_.Save(candidate_)) {
    // A failed write may have partially changed the persisted value.
    persistence_needs_restore_ = true;
    if (backend_.Save(current_)) persistence_needs_restore_ = false;
    else state_ = TrialState::RestoreFailed;
    return false;
  }
  current_ = candidate_;
  state_ = TrialState::Idle;
  return true;
}

bool DisplayTrial::Revert() {
  if (state_ == TrialState::Idle) return false;
  const bool display_restored = backend_.Apply(current_);
  const bool storage_restored = !persistence_needs_restore_ || backend_.Save(current_);
  if (storage_restored) persistence_needs_restore_ = false;
  if (!display_restored || !storage_restored) {
    state_ = TrialState::RestoreFailed;
    return false;
  }
  state_ = TrialState::Idle;
  return true;
}

void DisplayTrial::Tick(std::uint64_t now_ms) {
  if (state_ == TrialState::RestoreFailed) {
    Revert();
    return;
  }
  if (state_ == TrialState::AwaitingConfirmation && now_ms >= start_ms_ &&
      now_ms - start_ms_ >= kConfirmationTimeoutMs) Revert();
}

TrialState DisplayTrial::State() const { return state_; }
Resolution DisplayTrial::Current() const { return current_; }

}  // namespace n3::settings
