#include <rex/ppc/context.h>

// A host thread that runs the audio callback may not have gone through the
// guest threads' FPSCR initialization. Retain guest rounding and flush
// settings while adopting safe host exception masks on first callback.
void InitializeAudioCallbackFpscr(PPCContext& ctx) noexcept {
  using Register = rex::ppc::FPSCRRegister;
  const auto mask = rex::ppc::FPSCRPlatform::kExceptionMask;
  if ((ctx.fpscr.csr & mask) == mask) {
    return;
  }
  const auto guest = ctx.fpscr.csr & Register::kGuestMask;
  ctx.fpscr.InitHost();
  ctx.fpscr.RestoreGuestBits(guest);
}
