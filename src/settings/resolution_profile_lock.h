#pragma once
#include <filesystem>
namespace n3::settings {
// Exclusively owns the per-profile resolution journal for this process.
// Do not unlink the lock file while any process may hold it.
class ResolutionProfileLock {
 public:
  ResolutionProfileLock() = default;
  ~ResolutionProfileLock();
  ResolutionProfileLock(const ResolutionProfileLock&) = delete;
  ResolutionProfileLock& operator=(const ResolutionProfileLock&) = delete;
  bool Acquire(const std::filesystem::path& profile_directory);
  // Whether the last refusal was because another process holds it.
  bool held() const { return held_; }
 private:
  bool held_ = false;
#ifdef _WIN32
  void* handle_ = nullptr;
#else
  int fd_ = -1;
#endif
};
}  // namespace n3::settings
