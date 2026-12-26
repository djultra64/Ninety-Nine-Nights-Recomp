#pragma once

#include "settings/display_trial.h"

#include <cstdint>
#include <optional>

namespace n3::settings {

enum class PendingPhase { Prepared = 0, Testing = 1, Confirmed = 2 };
struct ResolutionPending {
  Resolution previous;
  Resolution candidate;
  PendingPhase phase;
};
enum class JournalStatus { Empty, Present, Corrupt, IoError };
struct JournalRead {
  JournalStatus status;
  std::optional<ResolutionPending> pending;
};

// Implementations must atomically write and replace complete records and
// attempt durable filesystem IO. A reported IO error may occur after a rename;
// recovery must reread the journal rather than assume that nothing changed.
class RestartJournal {
 public:
  virtual ~RestartJournal() = default;
  virtual JournalRead Load() = 0;
  virtual bool Write(const ResolutionPending& value) = 0;
  virtual bool SaveStable(Resolution value) = 0;
  virtual bool Clear() = 0;
  virtual bool Supports(Resolution value) const = 0;
};

struct BootResolution {
  Resolution resolution;
  bool needs_confirmation;
  bool ok;
};

// The host must apply BootResolution before creating rendering resources,
// display confirmations in the game's menu, and execute requested restarts.
class RestartResolutionTrial {
 public:
  static constexpr std::uint64_t kConfirmationTimeoutMs = 15000;
  static constexpr std::uint64_t kStartupTimeoutMs = 120000;
  explicit RestartResolutionTrial(RestartJournal& journal);
  bool Prepare(Resolution current, Resolution candidate);
  BootResolution OnBoot(Resolution fallback, std::uint64_t now_ms);
  bool BeginConfirmation(std::uint64_t now_ms);
  bool Confirm(std::uint64_t now_ms);
  bool Revert();
  void Tick(std::uint64_t now_ms);
  [[nodiscard]] bool RestartRequired() const;

 private:
  RestartJournal& journal_;
  std::optional<ResolutionPending> current_;
  std::uint64_t boot_ms_ = 0;
  std::optional<std::uint64_t> confirmation_ms_;
  bool restart_required_ = false;
  bool booted_ = false;
};

}  // namespace n3::settings
