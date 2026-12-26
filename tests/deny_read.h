#pragma once

// While a DenyRead is alive, its record cannot be read although it can still be
// replaced. Root reads it anyway, so check Works() first.

#include <filesystem>
#include <stdexcept>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <sddl.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

class DenyRead {
 public:
  static bool Works() {
#ifdef _WIN32
    return true;
#else
    return ::geteuid() != 0;
#endif
  }

#ifdef _WIN32
  explicit DenyRead(const std::filesystem::path& record) : record_(record) {
    if (!Apply(L"D:P(D;;0x1;;;WD)(A;;FA;;;WD)")) throw std::runtime_error("cannot deny the read");
  }
  ~DenyRead() { Apply(L"D:P(A;;FA;;;WD)"); }
#else
  explicit DenyRead(const std::filesystem::path& record) : record_(record) {
    if (::chmod(record_.c_str(), 0) != 0) throw std::runtime_error("cannot deny the read");
  }
  ~DenyRead() { ::chmod(record_.c_str(), 0600); }
#endif
  DenyRead(const DenyRead&) = delete;
  DenyRead& operator=(const DenyRead&) = delete;

 private:
#ifdef _WIN32
  bool Apply(const wchar_t* sddl) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &descriptor,
                                                              nullptr))
      return false;
    const bool set = SetFileSecurityW(record_.c_str(), DACL_SECURITY_INFORMATION, descriptor) != 0;
    LocalFree(descriptor);
    return set;
  }
#endif
  std::filesystem::path record_;
};
