#include "settings/resolution_profile_lock.h"
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
namespace n3::settings {
ResolutionProfileLock::~ResolutionProfileLock() {
#ifdef _WIN32
  if (handle_) CloseHandle(static_cast<HANDLE>(handle_));
#else
  if (fd_ >= 0) close(fd_);
#endif
}
bool ResolutionProfileLock::Acquire(const std::filesystem::path& profile_directory) {
  held_ = false;
  if (profile_directory.empty()) return false;
#ifdef _WIN32
  if (handle_) return false;
  const auto path = profile_directory / L"resolution.lock";
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    held_ = GetLastError() == ERROR_SHARING_VIOLATION;
    return false;
  }
  BY_HANDLE_FILE_INFORMATION info{};
  if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &info) ||
      (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
    CloseHandle(h); return false;
  }
  handle_ = h;
#else
  if (fd_ >= 0) return false;
  const auto path = profile_directory / "resolution.lock";
  const int f = open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
  if (f < 0) return false;
  struct stat info{};
  if (fstat(f, &info) != 0 || !S_ISREG(info.st_mode)) {
    close(f); return false;
  }
  if (flock(f, LOCK_EX | LOCK_NB) != 0) {
    held_ = errno == EWOULDBLOCK;
    close(f); return false;
  }
  fd_ = f;
#endif
  return true;
}
}  // namespace n3::settings
