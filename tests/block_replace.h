#pragma once

// While a BlockReplace is alive, replacing its record fails and the old record
// stays readable. On Linux the new file is staged and synced as usual and only
// the final renameat fails, so the executable must be linked with
// --wrap=renameat. Include from one source file per executable.

#include <filesystem>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

class BlockReplace {
 public:
  explicit BlockReplace(const std::filesystem::path& record)
      : handle_(CreateFileW(record.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr)) {
    if (handle_ == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot block the record");
  }
  ~BlockReplace() { CloseHandle(handle_); }

 private:
  HANDLE handle_;
};
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>

namespace block_replace {
inline std::string blocked_name;
inline int refused = 0;
}  // namespace block_replace

extern "C" int __real_renameat(int, const char*, int, const char*);

extern "C" int __wrap_renameat(int old_directory, const char* old_name, int new_directory,
                               const char* new_name) {
  if (block_replace::blocked_name != new_name)
    return __real_renameat(old_directory, old_name, new_directory, new_name);
  // Count only a replacement that had its new file ready.
  struct stat staged{};
  if (::fstatat(old_directory, old_name, &staged, AT_SYMLINK_NOFOLLOW) == 0 && staged.st_size > 0)
    ++block_replace::refused;
  errno = EIO;
  return -1;
}

class BlockReplace {
 public:
  explicit BlockReplace(const std::filesystem::path& record) {
    block_replace::blocked_name = record.filename().string();
    block_replace::refused = 0;
  }
  ~BlockReplace() { block_replace::blocked_name.clear(); }
  // Replacements that reached the rename and were refused there.
  int refused() const { return block_replace::refused; }
};
#endif
