// Stand-in for the SDK header in frame_rate_hooks_test.cpp.
#pragma once

#include <rex/kernel/memory_view.h>

namespace rex::kernel {

inline FakeGuestAddressSpace fake_guest_address_space;

}  // namespace rex::kernel

#define REX_GUEST_MEMORY() (&rex::kernel::fake_guest_address_space)
