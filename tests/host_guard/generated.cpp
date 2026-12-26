// As the generated code does on ELF: the function is __imp__<name>, and <name>
// is a weak alias of it that a hook replaces.
#include "generated/default/n3_recomp_init.h"

#define N3_GENERATED(name)                             \
  extern "C" void __imp__##name(PPCContext&, std::uint8_t*) {} \
  extern "C" __attribute__((weak, alias("__imp__" #name))) void name(PPCContext&, std::uint8_t*)

N3_GENERATED(sub_8253A590);
N3_GENERATED(sub_8258B6C8);
N3_GENERATED(sub_8258D160);
N3_GENERATED(sub_821A8030);
N3_GENERATED(sub_821A8B30);

const PPCFuncMapping kPPCFuncMappings[] = {
    {0x821A8030, sub_821A8030},
    {0x821A8B30, sub_821A8B30},
    {0x8253A590, sub_8253A590},
    {0x8258B6C8, sub_8258B6C8},
    {0x8258D160, sub_8258D160},
    {0, nullptr},
};

int GetRecompiledModule() { return 0; }
