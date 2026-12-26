#include <rex/ppc/context.h>

#include "generated/default/n3_recomp_init.h"

void InitializeAudioCallbackFpscr(PPCContext& ctx) noexcept;

// Verified audio callback for the supported XEX. The strong host symbol
// overrides ReXGlue's weak entry but runs the complete original guest code.
extern "C" void sub_8253A590(PPCContext& ctx, uint8_t* base) {
  InitializeAudioCallbackFpscr(ctx);
  __imp__sub_8253A590(ctx, base);
}
