#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cstdint>
#include <cstdio>
#include <immintrin.h>

#include <rex/ppc/context.h>

void InitializeAudioCallbackFpscr(PPCContext& ctx) noexcept;
extern "C" void sub_8253A590(PPCContext& ctx, uint8_t* base);
static unsigned callback_count = 0;
static bool callback_mask_ok = false;
static bool callback_host_mask_ok = false;
extern "C" void __imp__sub_8253A590(PPCContext& ctx, uint8_t*) {
  constexpr auto mask = rex::ppc::FPSCRPlatform::kExceptionMask;
  ++callback_count;
  callback_mask_ok = (ctx.fpscr.csr & mask) == mask;
  // The register the guest's arithmetic really runs under.
  callback_host_mask_ok = (_mm_getcsr() & mask) == mask;
}

#define CHECK(condition) \
  do { \
    if (!(condition)) { \
      std::fprintf(stderr, "FAILED: %s at line %d\n", #condition, __LINE__); \
      return 1; \
    } \
  } while (false)

int main() {
  const auto original = _mm_getcsr();
  PPCContext ctx{};
  // A fresh XHostThread context did not pass through XThread::Execute.
  ctx.fpscr.csr = 0;
  InitializeAudioCallbackFpscr(ctx);
  const auto mask = rex::ppc::FPSCRPlatform::kExceptionMask;
  CHECK((ctx.fpscr.csr & mask) == mask);
  CHECK((_mm_getcsr() & mask) == mask);

  // This inexact conversion used to raise SIGFPE in the real audio callback.
  ctx.fpscr.EnableFlushModeUnconditional();
  volatile int32_t input = 2147483647;
  volatile float result = _mm_cvtss_f32(_mm_cvtepi32_ps(_mm_set1_epi32(input)));
  CHECK(result > 0.0f);

  auto saved = ctx.fpscr.csr;
  InitializeAudioCallbackFpscr(ctx);
  CHECK(ctx.fpscr.csr == saved);

  PPCContext rounded_ctx{};
  rounded_ctx.fpscr.csr = static_cast<uint32_t>(
      rex::ppc::FPSCRRegister::kRoundMaskVal & SIMDE_MM_ROUND_DOWN) |
      static_cast<uint32_t>(rex::ppc::FPSCRRegister::kFlushMask);
  const auto guest_bits = rounded_ctx.fpscr.csr & rex::ppc::FPSCRRegister::kGuestMask;
  InitializeAudioCallbackFpscr(rounded_ctx);
  CHECK((rounded_ctx.fpscr.csr & rex::ppc::FPSCRRegister::kGuestMask) == guest_bits);
  CHECK((_mm_getcsr() & rex::ppc::FPSCRRegister::kGuestMask) == guest_bits);

  // A new PPCContext already masks every exception, so make both the context
  // and the thread need the initialization before the bridge runs.
  PPCContext callback_ctx{};
  callback_ctx.fpscr.csr = 0;
  _mm_setcsr(original & ~mask);
  sub_8253A590(callback_ctx, nullptr);
  _mm_setcsr(original);
  CHECK(callback_count == 1);
  CHECK(callback_mask_ok);
  CHECK(callback_host_mask_ok);
}
