#pragma once

#include <cstdint>

namespace n3::settings {

struct Resolution {
  std::uint32_t width;
  std::uint32_t height;
  bool operator==(const Resolution&) const = default;
};

// The actual game's graphics implementation must supply this interface.
class DisplayBackend {
 public:
  virtual ~DisplayBackend() = default;
  virtual bool Supports(Resolution resolution) const = 0;
  virtual bool Apply(Resolution resolution) = 0;
  virtual bool Save(Resolution resolution) = 0;
};

enum class TrialState { Idle, AwaitingConfirmation, RestoreFailed };

// Time arguments are monotonic milliseconds supplied by the platform.
class DisplayTrial {
 public:
  static constexpr std::uint64_t kConfirmationTimeoutMs = 15000;

  DisplayTrial(DisplayBackend& backend, Resolution current);
  bool Begin(Resolution candidate, std::uint64_t now_ms);
  bool Keep(std::uint64_t now_ms);
  bool Revert();
  void Tick(std::uint64_t now_ms);
  [[nodiscard]] TrialState State() const;
  [[nodiscard]] Resolution Current() const;

 private:
  DisplayBackend& backend_;
  Resolution current_;
  Resolution candidate_;
  std::uint64_t start_ms_ = 0;
  TrialState state_ = TrialState::Idle;
  bool persistence_needs_restore_ = false;
};

}  // namespace n3::settings
