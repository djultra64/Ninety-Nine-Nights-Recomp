// Stand-in for the SDK header in frame_rate_hooks_test.cpp.
#pragma once

namespace rex {

class SettingOwner {
 public:
  explicit SettingOwner(const char*) {}
};

template <typename T>
struct FakeSetting {
  T value;
  const T& Get() const { return value; }
};

}  // namespace rex

// The default only: the constraints and flags of the real setting are dropped.
#define REX_SETTING(type, name, initial, ...) rex::FakeSetting<type> name{initial}
