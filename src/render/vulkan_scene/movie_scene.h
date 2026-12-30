// The movie side of the mission module: who owns the display, and its drawing.
// Original work: djultra64. Every call but mailbox() and epoch() is on the present thread.
#pragma once

#include "movie.h"

namespace n3::vk_scene::movie_scene {

// The one the guest's hooks fill.
movie::Mailbox& mailbox() noexcept;
// Zero unless a movie owns the display. Any thread.
std::uint64_t epoch() noexcept;
// Once the scene has a device. On failure the game keeps drawing its movies.
void open(const BorrowedDevice& lender, const std::filesystem::path& shaders) noexcept;
// False when no movie owns the display; then the mission draws.
bool prepare(VkCommandBuffer commands, std::uint32_t slot, VkRenderPass pass, VkFormat format,
             VkImageView hud, const std::uint32_t* gamma) noexcept;
// Each true when this paint was the movie's, and then the mission must not take it.
bool compose(VkCommandBuffer commands) noexcept;
bool presented() noexcept;
void shutdown() noexcept;

}  // namespace n3::vk_scene::movie_scene
