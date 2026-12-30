// The guest's movie draw and the two ends of a movie, handed to the native renderer.
// Original work: djultra64. Linked into the private host with the mission module.
//
// Only the draw is replaced: the decoder, the sound, the pacing and the skip run as they did.
#include "generated/default/n3_recomp_init.h"

#include "movie_frame.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <rex/kernel/memory_view.h>
#include <rex/kernel/title_runtime.h>
#include <rex/ppc/context.h>

extern "C" n3::movie::Mailbox* n3_movie_mailbox() noexcept;

namespace {

struct Guest {
  bool Word(std::uint32_t address, std::uint32_t& value) const {
    const auto* memory = REX_GUEST_MEMORY();
    if (!memory) return false;
    const auto loaded = memory->GetView().template TryLoad<rex::u32>(address);
    if (loaded) value = *loaded;
    return loaded.has_value();
  }

  // Page by page: each one is checked and translated on its own.
  bool Copy(std::uint32_t address, void* to, std::size_t size) const {
    const auto* memory = REX_GUEST_MEMORY();
    if (!memory) return false;
    const auto view = memory->GetView();
    auto* out = static_cast<std::uint8_t*>(to);
    while (size) {
      const auto part = std::min<std::size_t>(size, 0x1000 - (address & 0xFFF));
      const auto* from = view.template TryTranslateVirtual<const rex::u8*>(address);
      if (!from) return false;
      std::memcpy(out, from, part);
      out += part;
      address += static_cast<std::uint32_t>(part);
      size -= part;
    }
    return true;
  }
};

void Close() {
  if (auto* box = n3_movie_mailbox()) box->close();
}

}  // namespace

// Draws the current picture of the player's state at 0x82B5A360.
extern "C" void sub_8227A1F0(PPCContext& ctx, uint8_t* base) {
  // The engine player in 8227B1D0 binds a texture, draws the video into it, then
  // restores the previous target. The menu samples that texture behind its 3D
  // objects. Keep the single draw on that Vulkan attachment. Treating this as a
  // full-screen visit would remove the producer and leave the menu backdrop black.
  // Only the stand-alone player in 8227AA60 owns the final screen.
  if (ctx.lr != 0x8227AE54u) {
    __imp__sub_8227A1F0(ctx, base);
    return;
  }
  auto* box = n3_movie_mailbox();
  if (!box) {
    __imp__sub_8227A1F0(ctx, base);
    return;
  }
  const auto result = n3::movie::draw(*box, Guest{}, [&] { __imp__sub_8227A1F0(ctx, base); });
  static bool told = false;  // Guest thread.
  if (!told && (result == n3::movie::Read::unreadable || result == n3::movie::Read::invalid)) {
    told = true;
    std::fprintf(stderr, "N3 movie: a decoded picture was not %s\n",
                 result == n3::movie::Read::invalid ? "understood" : "readable");
  }
}

// The player that runs its own loop: it has closed its movie when it returns.
extern "C" void sub_8227AA60(PPCContext& ctx, uint8_t* base) {
  __imp__sub_8227AA60(ctx, base);
  Close();
}

// The close of the player that the engine ticks.
extern "C" void sub_8227A8F0(PPCContext& ctx, uint8_t* base) {
  Close();
  __imp__sub_8227A8F0(ctx, base);
}
