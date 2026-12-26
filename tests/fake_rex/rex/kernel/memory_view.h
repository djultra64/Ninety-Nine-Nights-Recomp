// Stand-in for the SDK header in frame_rate_hooks_test.cpp: big-endian guest
// memory of 64 KiB whose first page is unreadable, as the guest's page 0 is.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace rex {

using u8 = uint8_t;
using u32 = uint32_t;
using u64 = uint64_t;

namespace kernel {

inline std::array<uint8_t, 0x10000> fake_guest_memory{};

struct MemoryView {
  template <typename T>
  std::optional<T> TryLoad(uint32_t address) const {
    if (address < 0x100 || address > fake_guest_memory.size() - sizeof(T)) return std::nullopt;
    T value = 0;
    for (size_t i = 0; i < sizeof(T); ++i) {
      value = static_cast<T>((value << 8) | fake_guest_memory[address + i]);
    }
    return value;
  }
};

struct FakeGuestAddressSpace {
  MemoryView GetView() const { return {}; }
};

}  // namespace kernel
}  // namespace rex
