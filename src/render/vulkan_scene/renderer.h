#pragma once

#include "scene.h"

// Types only: the renderer resolves every entry point at run time.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

#include <exception>
#include <memory>
#include <string>

struct SDL_Window;

namespace n3::vk_scene {

class Presentation;

struct HistoryReport {
    std::uint32_t copied{}, drawn{}, skipped{};
};

// GPU time of an earlier image, `age` recordings ago. No measurement if zero.
struct GpuTime {
    std::uint64_t scene_ns{}, output_ns{};  // The second covers every screen pass.
    std::uint32_t age{};
};

class VulkanError : public std::exception {
public:
    VulkanError(VkResult result, const char* operation) noexcept;
    const char* what() const noexcept override { return message_; }
    VkResult result;

private:
    char message_[128]{};
};

// A Vulkan 1.3 device that belongs to someone else. It must have been created with
// dynamicRendering, synchronization2 and, where supported, samplerAnisotropy.
// These cannot be queried from a VkDevice, so the renderer trusts the owner.
struct BorrowedDevice {
    PFN_vkGetInstanceProcAddr get_instance_proc_addr{};
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    // Direct upload: the caller grants exclusive access to this queue during
    // construction. Leave null to hand off the submission through dispatch.
    VkQueue queue{};
    std::uint32_t queue_family{};  // Also the family of the command buffers given to record().
    std::uint32_t frame_slots{3};  // Submissions the owner may have in flight.

    // Optional synchronous handoff for the sole upload. Dispatch may send the
    // work to the owner's thread, which submits to queue_family under the owner's
    // queue synchronization and releases the queue before acknowledging it.
    // Return VK_SUCCESS only after submission. Any other result means no new
    // work is pending. The submit-info pointers and context must remain valid
    // until dispatch returns. The constructor then waits on its own thread.
    void* dispatch_context{};
    VkResult (*dispatch)(void*, PFN_vkQueueSubmit2, const VkSubmitInfo2*, VkFence) noexcept {};

    bool timed{};  // Diagnostic: measure every record() on the GPU.
};

// Standalone: a null window selects an offscreen target. A capture is an explicit
// readback, always outside the timed interval. The frame path uses no per-draw waits.
class Renderer {
public:
    Renderer(SDL_Window* window, const std::filesystem::path& shaders,
             const Scene& scene, std::uint32_t width, std::uint32_t height);
    // Borrowed: creates no window, device or swapchain. Submits the upload using
    // the direct queue or dispatch and waits for completion on the constructing
    // thread. Afterwards use record() and output(); draw() and finish() throw.
    Renderer(const BorrowedDevice& lender, const std::filesystem::path& shaders,
             const Scene& scene, std::uint32_t width, std::uint32_t height);
    // Borrowed: never waits. The owner must have drained every submission that used
    // record() or output(), and destroys its device later.
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // False if the window could not accept this frame. Do not count it.
    bool draw(const Frame& frame, Image* capture = nullptr,
              Presentation* feedback = nullptr, int index = 0);
    void finish();

    // Borrowed: adds the whole scene to a primary command buffer that is recording and
    // outside any render pass. Call it at most once per submission, with a slot below
    // frame_slots that the GPU no longer uses. Submit every successful recording in call
    // order on the same graphics queue. It neither submits nor waits, and it throws
    // before recording anything. Graphics state (pipeline, descriptor sets, push constants,
    // buffers, viewport, scissor) is undefined afterwards: bind everything again.
    void record(VkCommandBuffer commands, std::uint32_t slot, const Frame& frame);
    // Borrowed: the width x height R8G8B8A8_UNORM result, the same view for every slot,
    // with the screen effects and bloom of the frame applied and no HUD.
    // After record() it is in SHADER_READ_ONLY_OPTIMAL for fragment shader sampling, and
    // keeps that content until the next record(). Its alpha has no meaning.
    VkImageView output() const;
    // Size of the color and depth targets, independent of desktop scaling.
    VkExtent2D render_extent() const noexcept;

    // Per recorded (borrowed) or submitted (standalone) image, with quad counts.
    // A standalone draw skipped before submission reports zero.
    HistoryReport history_report() const noexcept;
    // Borrowed and timed: read by the last record() from the slot that it reused.
    GpuTime gpu_time() const noexcept;

    // Full-screen passes that could be created: 0 none, 1 all but depth of field, 2 all.
    unsigned screen_passes() const noexcept;
    // Whether the pipelines of Frame::marks_drawn and extras_drawn exist, and those of the
    // lens flare, the clouds and the liquids.
    bool draws_extras() const noexcept;
    bool draws_flare() const noexcept;
    bool draws_sparks() const noexcept;
    bool draws_liquids() const noexcept;

    // Triangles skipped by splitting internal static ranges in the most
    // recent standalone draw, including the shadow pass. Excludes end trims.
    std::uint64_t skipped_by_splits() const noexcept;
    std::string device() const;
private:
    struct Impl;
    std::unique_ptr<Impl> state_;
};

}  // namespace n3::vk_scene
