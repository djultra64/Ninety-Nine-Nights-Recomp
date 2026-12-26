// The parts of the generated header the host uses.
#pragma once

#include <cstddef>
#include <cstdint>

struct PPCContext {};
using PPCFunc = void(PPCContext&, std::uint8_t*);
struct PPCFuncMapping {
  std::size_t address;
  PPCFunc* host;
};

extern "C" PPCFunc sub_821A8030, __imp__sub_821A8030;
extern "C" PPCFunc sub_821A8B30, __imp__sub_821A8B30;
extern "C" PPCFunc sub_8253A590, __imp__sub_8253A590;
extern "C" PPCFunc sub_8258B6C8, __imp__sub_8258B6C8;
extern "C" PPCFunc sub_8258D160, __imp__sub_8258D160;
extern const PPCFuncMapping kPPCFuncMappings[];

int GetRecompiledModule();
