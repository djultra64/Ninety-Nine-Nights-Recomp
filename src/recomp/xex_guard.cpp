#include "xex_guard.h"

#include <array>
#include <cstdint>
#include <string>
#include <system_error>

#include "sha256.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace n3 {
namespace {
constexpr uint64_t kMaximumXexSize = 256u * 1024u * 1024u;
}

bool VerifyFileSha256(const std::filesystem::path& path, std::string_view expected,
                      std::string& error) {
  error.clear();
  sha256::SHA256 hash;
  std::array<char, 65536> buffer{};
  uint64_t total = 0;

#ifdef _WIN32
  // Disallow writes/deletion during hashing and check the opened handle.
  HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    error = "Game executable cannot be opened.";
    return false;
  }
  struct Guard { HANDLE h; ~Guard() { CloseHandle(h); } } guard{handle};
  BY_HANDLE_FILE_INFORMATION before{};
  if (GetFileType(handle) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle, &before) ||
      (before.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
    error = "Game executable is not a regular file.";
    return false;
  }
  const uint64_t size = (uint64_t(before.nFileSizeHigh) << 32) | before.nFileSizeLow;
  if (size > kMaximumXexSize) {
    error = "Game executable exceeds the size limit.";
    return false;
  }
  for (;;) {
    DWORD count = 0;
    if (!ReadFile(handle, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr)) {
      error = "Game executable could not be read completely.";
      return false;
    }
    if (count == 0) break;
    total += count;
    if (total > kMaximumXexSize) {
      error = "Game executable exceeds the size limit.";
      return false;
    }
    hash.add(buffer.data(), count);
  }
  BY_HANDLE_FILE_INFORMATION after{};
  if (!GetFileInformationByHandle(handle, &after) || total != size ||
      before.nFileSizeHigh != after.nFileSizeHigh || before.nFileSizeLow != after.nFileSizeLow ||
      CompareFileTime(&before.ftLastWriteTime, &after.ftLastWriteTime) != 0) {
    error = "Game executable changed while being read.";
    return false;
  }
#else
  // Opening nonblocking prevents a replaced FIFO from hanging the process.
  // Reject symlinks and validate the opened object with fstat.
  const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    error = "Game executable cannot be opened.";
    return false;
  }
  struct Guard { int fd; ~Guard() { ::close(fd); } } guard{fd};
  struct stat before{};
  if (::fstat(fd, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size < 0) {
    error = "Game executable is not a regular file.";
    return false;
  }
  const uint64_t size = static_cast<uint64_t>(before.st_size);
  if (size > kMaximumXexSize) {
    error = "Game executable exceeds the size limit.";
    return false;
  }
  for (;;) {
    const auto count = ::read(fd, buffer.data(), buffer.size());
    if (count < 0 && errno == EINTR) continue;
    if (count < 0) {
      error = "Game executable could not be read completely.";
      return false;
    }
    if (count == 0) break;
    total += static_cast<uint64_t>(count);
    if (total > kMaximumXexSize) {
      error = "Game executable exceeds the size limit.";
      return false;
    }
    hash.add(buffer.data(), static_cast<size_t>(count));
  }
  struct stat after{};
  if (::fstat(fd, &after) != 0 || total != size || before.st_size != after.st_size ||
      before.st_mtim.tv_sec != after.st_mtim.tv_sec || before.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
      before.st_ctim.tv_sec != after.st_ctim.tv_sec || before.st_ctim.tv_nsec != after.st_ctim.tv_nsec) {
    error = "Game executable changed while being read.";
    return false;
  }
#endif
  if (hash.getHash() != expected) {
    error = "Unsupported game executable: SHA-256 does not match this build.";
    return false;
  }
  return true;
}

bool VerifyGameExecutable(const std::filesystem::path& root, std::string_view entry,
                          const std::filesystem::path& overlay, std::string_view expected,
                          std::string& error) {
  error.clear();
  if (entry != "default.xex") {
    error = "title.entry must stay default.xex: this build holds the code of that executable only.";
    return false;
  }
  if (!overlay.empty()) {
    error = "title.game_vfs_overlay is not supported: its files would replace the verified game.";
    return false;
  }
  // The mount follows links, as the Linux game folder is made of them, so check
  // the file the SDK will read.
  std::error_code unresolved;
  const auto xex = std::filesystem::canonical(root / "default.xex", unresolved);
  if (unresolved) {
    error = "Game executable cannot be opened.";
    return false;
  }
  if (!VerifyFileSha256(xex, expected, error)) return false;
  // The game mount ignores case, so look at every name in the folder.
  std::error_code ec;
  for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    const std::u8string original = it->path().filename().u8string();
    std::u8string name = original;
    for (char8_t& c : name) {
      if (c >= u8'A' && c <= u8'Z') c = static_cast<char8_t>(c - u8'A' + u8'a');
    }
    if (name == u8"default.xexp") {
      error = "The game folder holds a default.xexp patch, which would change the verified game.";
      return false;
    }
    if (name == u8"default.xex" && original != name) {
      error = "The game folder holds a second default.xex under another spelling.";
      return false;
    }
  }
  if (ec) {
    error = "Game folder cannot be listed.";
    return false;
  }
  return true;
}

}  // namespace n3
