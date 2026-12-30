#pragma once

#include "renderer.h"  // BorrowedDevice and Vulkan without prototypes.

#include "fps60/movie_frame.h"

#include <cstdint>
#include <filesystem>
#include <memory>

namespace n3::vk_scene {

// Draws a decoded movie picture under the guest's UI, straight into the owner's render
// pass. Like Composite, it never submits, waits or uses the borrowed queue.
class MovieDraw {
public:
    // Loads compose.vert.spv and movie.frag.spv from `shaders`.
    MovieDraw(const BorrowedDevice& lender, const std::filesystem::path& shaders);
    // The owner must have drained every submission that used it.
    ~MovieDraw();
    MovieDraw(const MovieDraw&) = delete;
    MovieDraw& operator=(const MovieDraw&) = delete;

    // Outside any render pass, once per submission, with a slot the GPU no longer uses.
    // Records the upload of a picture the slot does not hold yet. `hud`, `gamma`, `pass`
    // and `format` are as for Composite::prepare. Throws, and then compose() draws nothing.
    void prepare(std::uint32_t slot, VkCommandBuffer commands, VkRenderPass pass, VkFormat format,
                 VkImageView hud, const std::uint32_t* gamma, const movie::Picture& picture);
    // Once, inside the pass, covering the viewport of the whole screen of the game.
    void compose(VkCommandBuffer commands) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> state_;
};

}  // namespace n3::vk_scene
