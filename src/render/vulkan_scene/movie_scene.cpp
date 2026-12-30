#include "movie_scene.h"  // First: it includes Vulkan without prototypes.

#include <cstdio>
#include <memory>

namespace n3::vk_scene::movie_scene {
namespace {

std::unique_ptr<MovieDraw> draw;
bool composed{};

void report(const char* what) noexcept { std::fprintf(stderr, "N3 Vulkan movie: %s\n", what); }

// The game draws its movies again, so that no failure here leaves them black.
void give_up(const char* what) noexcept {
    report(what);
    mailbox().disable();
}

// movie.frag writes display-encoded colours, as compose.frag does.
bool encodes_srgb(VkFormat format) noexcept {
    return format == VK_FORMAT_R8G8B8A8_SRGB || format == VK_FORMAT_B8G8R8A8_SRGB ||
           format == VK_FORMAT_A8B8G8R8_SRGB_PACK32;
}

}  // namespace

movie::Mailbox& mailbox() noexcept {
    static movie::Mailbox box;
    return box;
}

std::uint64_t epoch() noexcept { return mailbox().epoch(); }

void open(const BorrowedDevice& lender, const std::filesystem::path& shaders) noexcept {
    shutdown();
    try {
        draw = std::make_unique<MovieDraw>(lender, shaders);
        mailbox().enable();
    } catch (const std::exception& e) {
        give_up(e.what());
    } catch (...) {
        give_up("unknown error");
    }
}

bool prepare(VkCommandBuffer commands, std::uint32_t slot, VkRenderPass pass, VkFormat format,
             VkImageView hud, const std::uint32_t* gamma) noexcept {
    composed = false;
    if (!draw) return false;
    try {
        const auto picture = mailbox().latest();
        if (!picture) return false;
        if (encodes_srgb(format)) {
            give_up("an sRGB display is not supported");
            return false;
        }
        draw->prepare(slot, commands, pass, format, hud, gamma, *picture);
        composed = true;
        return true;
    } catch (const std::exception& e) {
        give_up(e.what());
    } catch (...) {
        give_up("unknown error");
    }
    return false;
}

bool compose(VkCommandBuffer commands) noexcept {
    if (composed) draw->compose(commands);
    return composed;
}

bool presented() noexcept {
    const bool was = composed;
    composed = false;
    return was;
}

void shutdown() noexcept {
    mailbox().disable();
    composed = false;
    draw.reset();
}

}  // namespace n3::vk_scene::movie_scene
