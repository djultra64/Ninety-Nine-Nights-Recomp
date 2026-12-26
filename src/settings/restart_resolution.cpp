#include "settings/restart_resolution.h"

namespace n3::settings {

RestartResolutionTrial::RestartResolutionTrial(RestartJournal& journal) : journal_(journal) {}

bool RestartResolutionTrial::Prepare(Resolution current, Resolution candidate) {
  if (current_ || current == candidate || !journal_.Supports(current) ||
      !journal_.Supports(candidate) || journal_.Load().status != JournalStatus::Empty)
    return false;
  return journal_.Write({current, candidate, PendingPhase::Prepared});
}

BootResolution RestartResolutionTrial::OnBoot(Resolution fallback, std::uint64_t now_ms) {
  if (booted_) return {fallback, false, false};
  booted_ = true;
  current_.reset();
  confirmation_ms_.reset();
  restart_required_ = false;
  const auto record = journal_.Load();
  if (record.status == JournalStatus::Empty) return {fallback, false, true};
  if (record.status != JournalStatus::Present || !record.pending)
    return {fallback, false, false};
  auto pending = *record.pending;
  if (!journal_.Supports(pending.previous) || !journal_.Supports(pending.candidate) ||
      pending.previous == pending.candidate)
    return {fallback, false, false};

  switch (pending.phase) {
    case PendingPhase::Prepared:
      pending.phase = PendingPhase::Testing;
      if (!journal_.Write(pending)) return {pending.previous, false, false};
      current_ = pending;
      boot_ms_ = now_ms;
      return {pending.candidate, true, true};
    case PendingPhase::Testing:
      if (!journal_.SaveStable(pending.previous) || !journal_.Clear())
        return {pending.previous, false, false};
      return {pending.previous, false, true};
    case PendingPhase::Confirmed:
      if (!journal_.SaveStable(pending.candidate) || !journal_.Clear())
        return {pending.previous, false, false};
      return {pending.candidate, false, true};
  }
  return {fallback, false, false};
}

bool RestartResolutionTrial::BeginConfirmation(std::uint64_t now_ms) {
  if (!current_ || confirmation_ms_ || now_ms < boot_ms_) return false;
  if (now_ms - boot_ms_ >= kStartupTimeoutMs) {
    Revert();
    return false;
  }
  confirmation_ms_ = now_ms;
  return true;
}

bool RestartResolutionTrial::Confirm(std::uint64_t now_ms) {
  if (!current_ || !confirmation_ms_ || now_ms < *confirmation_ms_) return false;
  if (now_ms - *confirmation_ms_ >= kConfirmationTimeoutMs) {
    Revert();
    return false;
  }
  auto confirmed = *current_;
  confirmed.phase = PendingPhase::Confirmed;
  if (!journal_.Write(confirmed)) return false;
  current_.reset();
  if (!journal_.SaveStable(confirmed.candidate) || !journal_.Clear()) return false;
  return true;
}

bool RestartResolutionTrial::Revert() {
  if (!current_) return false;
  if (!journal_.SaveStable(current_->previous) || !journal_.Clear()) return false;
  current_.reset();
  restart_required_ = true;
  return true;
}

void RestartResolutionTrial::Tick(std::uint64_t now_ms) {
  if (!current_ || now_ms < boot_ms_) return;
  if (confirmation_ms_) {
    if (now_ms >= *confirmation_ms_ && now_ms - *confirmation_ms_ >= kConfirmationTimeoutMs)
      Revert();
  } else if (now_ms - boot_ms_ >= kStartupTimeoutMs) {
    Revert();
  }
}

bool RestartResolutionTrial::RestartRequired() const { return restart_required_; }

}  // namespace n3::settings
