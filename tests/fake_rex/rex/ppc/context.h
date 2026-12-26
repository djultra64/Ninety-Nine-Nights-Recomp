// Stand-in for the SDK header in frame_rate_hooks_test.cpp.
#pragma once

#include <cstdint>

union PPCRegister {
  uint64_t u64;
  uint32_t u32;
};

struct PPCContext {
  PPCRegister r3;
};
