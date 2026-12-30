#pragma once

#include <vulkan/vulkan_core.h>

#include <cstdint>
#include <filesystem>
#include <memory>

namespace n3::vk_scene {

struct BorrowedDevice;  // renderer.h

// Draws the native scene and the original HUD over the owner's window, inside the owner's
// render pass. It never submits, waits or uses the borrowed queue. Every image it samples
// must be in SHADER_READ_ONLY_OPTIMAL when the commands run.
class Composite {
public:
    // `output` is Renderer::output() and must outlive this object.
    Composite(const BorrowedDevice& lender, const std::filesystem::path& shaders, VkImageView output);
    // The owner must have drained every submission that used compose().
    ~Composite();
    Composite(const Composite&) = delete;
    Composite& operator=(const Composite&) = delete;

    // Call once per submission, before compose(), with a slot the GPU no longer uses. `pass`
    // has one single-sample color attachment of `format` and no depth; passes with the same
    // format share a pipeline. The first use of a format compiles one.
    // `hud` holds rgb already multiplied by its coverage, and in alpha how much of the world
    // shows through. Null when the game draws no HUD. It must live until the submission retires.
    // `gamma` is the display ramp, applied to world and HUD together: 256 entries, each with
    // 10 bits of blue, green and red from the low bits up. Copied here. Null for identity.
    // Throws on failure, and then the next compose() draws nothing.
    void prepare(std::uint32_t slot, VkRenderPass pass, VkFormat format, VkImageView hud,
                 const std::uint32_t* gamma, bool cinematic = false);
    // Records the last prepare() once, in subpass 0 of its pass, covering the viewport the
    // owner has set. Leaves its own pipeline, descriptor set and push constants bound.
    void compose(VkCommandBuffer commands) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> state_;
};

}  // namespace n3::vk_scene
