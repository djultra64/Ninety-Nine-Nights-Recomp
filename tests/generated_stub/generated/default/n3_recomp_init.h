// Stands in for the header codegen writes, for tests built on the SDK's headers:
// the guest functions the host sources name, declared as codegen declares them.
#pragma once

#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>

#define N3_GUEST_FUNCTION(name) \
  REX_EXTERN(name);             \
  REX_EXTERN(__imp__##name)

N3_GUEST_FUNCTION(sub_821272F0);
N3_GUEST_FUNCTION(sub_821A8030);
N3_GUEST_FUNCTION(sub_821A8B30);
N3_GUEST_FUNCTION(sub_821CB2C8);
N3_GUEST_FUNCTION(sub_821CD950);
N3_GUEST_FUNCTION(sub_8253A590);
N3_GUEST_FUNCTION(sub_8258B6C8);
N3_GUEST_FUNCTION(sub_8258D160);

#undef N3_GUEST_FUNCTION
