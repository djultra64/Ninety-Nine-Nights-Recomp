#pragma once

#include "mission_sample.h"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

namespace n3::mission {

// Development only. U is the sole producer. Capture does not depend on SDK
// frame substitution and must not alter the ready signal on an I/O error.
class Capture {
 public:
  Capture() = default;
  Capture(const Capture&) = delete;
  Capture& operator=(const Capture&) = delete;
  ~Capture() { if (fd_ >= 0) ::close(fd_); }

  template<class Memory>
  void offer(const Memory& reader) {
    if (!path_ || !*path_ || count_ == kLimit) return;
    if (fd_ < 0) {
      if (arm_ && *arm_ && ::access(arm_, F_OK) != 0) return;
      fd_ = ::open(path_, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
      if (fd_ < 0) {
        count_ = kLimit;
        return;
      }
    }
    record_.time_ns = now();
    record_.status = read_sample(reader, record_.sample);
    record_.read_ns = uint32_t(std::min<uint64_t>(UINT32_MAX, now() - record_.time_ns));
    size_t written = 0;
    while (written < sizeof(record_)) {
      const auto n = ::write(fd_, reinterpret_cast<const char*>(&record_) + written,
                             sizeof(record_) - written);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) {
        count_ = kLimit;
        return;
      }
      written += size_t(n);
    }
    if (++count_ == kLimit) {
      ::close(fd_);
      fd_ = -1;
    }
  }

 private:
  static uint64_t now() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
  }

  const char* path_ = std::getenv("N3_VK_FEED");
  const char* arm_ = std::getenv("N3_VK_ARM");
  int fd_ = -1;
  uint32_t count_{};
  Record record_;
};

}  // namespace n3::mission
