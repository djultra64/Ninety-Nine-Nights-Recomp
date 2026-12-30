#include "renderer.h"
#include "presentation.h"

// Every entry point is resolved at run time, so no Vulkan library is linked.
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_loadso.h>
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <utility>

namespace n3::vk_scene {

VulkanError::VulkanError(VkResult value, const char* operation) noexcept : result(value) {
    std::snprintf(message_, sizeof(message_), "vulkan_scene: %s failed with VkResult %d",
                  operation, static_cast<int>(value));
}

namespace {

constexpr std::uint32_t frames_in_flight = 2;  // Standalone. A lender states its own count.
constexpr std::uint32_t shadow_size = 3072;  // Over at most 4200 units. The game uses 1600.
constexpr VkExtent2D reflection_extent{512, 512};
constexpr float water_crest = 10.f;
constexpr std::uint32_t material_slots = std::tuple_size_v<decltype(Batch::textures)>;
// The game draws the clouds with the scene, at 720 lines. Up close the points are so large
// that half of these lines are enough, and all of them would take more than 1 ms.
constexpr std::uint32_t cloud_rows = 540;
constexpr float cloud_fill = 1e7f;
constexpr float max_anisotropy = 4.0f;
constexpr VkDeviceSize texture_block_size = VkDeviceSize{128} << 20;
constexpr VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkFormat depth_format = VK_FORMAT_D32_SFLOAT;
constexpr VkSampleCountFlagBits scene_samples = VK_SAMPLE_COUNT_4_BIT;
// Drawn at 1x, then sampled by the next pass or the borrower, or copied by the
// histories, blits and captures.
constexpr VkImageUsageFlags resolved_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                             VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
constexpr VkClearColorValue sky_color{{0.53f, 0.70f, 0.90f, 1.0f}};
constexpr VkClearColorValue reflection_clear{{192.f / 255.f, 192.f / 255.f, 1.f, 1.f}};
// D32 scales the constant term by 2^-24 for depths in [0.5, 1): 512 is about 3e-5.
// The scene shader subtracts its own bias on top of this one.
constexpr float shadow_bias_constant = 512.0f;
constexpr float shadow_bias_slope = 1.0f;
// A hidden window may never return an image: give up so the caller can process events.
constexpr std::uint64_t acquire_timeout_ns = 100'000'000;

constexpr VkShaderStageFlags both_stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
// The flare samples its disc in the vertex stage.
constexpr VkPipelineStageFlags2 texture_stages =
    VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
constexpr VkPipelineStageFlags2 depth_stages =
    VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
constexpr VkPipelineStageFlags2 transfer_stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error("vulkan_scene: " + message);
}

// Positive results (suboptimal, incomplete) are successes that callers may inspect.
void check(VkResult result, const char* operation) {
    if (result < 0) throw VulkanError(result, operation);
}

void check_sdl(bool ok, const char* operation) {
    if (!ok) fail(std::string(operation) + ": " + SDL_GetError());
}

template <class T>
T make(VkStructureType type) {
    T value{};
    value.sType = type;
    return value;
}

template <class T, class Query>
std::vector<T> enumerate(const char* operation, Query query) {
    std::uint32_t count = 0;
    check(query(&count, nullptr), operation);
    std::vector<T> values(count);
    if (count != 0) check(query(&count, values.data()), operation);
    values.resize(count);
    return values;
}

constexpr VkDeviceSize align_up(VkDeviceSize value, VkDeviceSize alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

template <class T>
VkDeviceSize byte_size(const std::vector<T>& values) {
    return VkDeviceSize{values.size()} * sizeof(T);
}

bool refracts(Kind kind) { return kind == Kind::waterglass || kind == Kind::ryvius || kind == Kind::orb; }

std::vector<std::uint32_t> read_spirv(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) fail("cannot open shader " + path.string());
    const std::streamoff size = file.tellg();
    if (size < 20 || size % 4 != 0) fail("invalid SPIR-V size in " + path.string());
    std::vector<std::uint32_t> words(static_cast<std::size_t>(size) / 4);
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(words.data()), size)) fail("cannot read shader " + path.string());
    if (words[0] != 0x07230203u) fail("not a SPIR-V module: " + path.string());
    return words;
}

void validate(const Scene& scene) {
    if (scene.images.empty() || scene.vertices.empty() || scene.indices.empty() ||
        scene.instances.empty() || scene.batches.empty()) {
        fail("the scene has no images, geometry, instances or batches");
    }
    for (const auto cube : scene.environment_cubes)
        if (cube >= scene.images.size() || scene.images[cube].layers != 6) fail("missing environment cube");
    if (std::ranges::max(scene.indices) >= scene.vertices.size()) fail("an index is out of range");
    if (!scene.instance_capacity && scene.crowd_count) {
        fail("the scene has an invalid crowd table");
    }
    const auto& catalog = scene.profile.particles;
    const auto& particle_textures = catalog.textures;
    if (particle_textures.size() > mission::kParticleTextures) fail("too many particle textures");
    const auto particle_count = scene.particle_pack ? particle_textures.size() : 0;
    if (catalog.meshes.size() > 192 || catalog.mesh_textures.size() > 128 ||
        catalog.meshes.empty() != catalog.mesh_textures.empty() ||
        (!scene.particle_pack && !catalog.meshes.empty()))
        fail("invalid effect mesh catalog");
    for (std::size_t i = 0; i < scene.images.size(); ++i) {
        const Image& image = scene.images[i];
        const bool layout = image.volume ? image.layers == 1 && image.depth != 0 :
            image.depth == 1 && (image.layers == 1 || (image.layers == 6 && image.width == image.height));
        const auto planes = image.volume ? image.depth : image.layers;
        const auto texels = image.rgba.size() / 4;
        if (!image.width || !image.height || !layout || image.rgba.size() % 4 ||
            texels % planes || texels / planes != std::uint64_t{image.width} * image.height) {
            fail("image " + std::to_string(i) + " is not tightly packed RGBA8");
        }
    }
    std::size_t next_particle = 0, next_effect = 0;
    for (std::size_t i = 0; i < scene.batches.size(); ++i) {
        const Batch& batch = scene.batches[i];
        const std::string name = "batch " + std::to_string(i);
        if (std::uint64_t{batch.first_index} + batch.index_count > scene.indices.size()) {
            fail(name + " exceeds the index buffer");
        }
        if (std::uint64_t{batch.first_instance} + batch.instance_count > scene.instances.size()) {
            fail(name + " exceeds the instance buffer");
        }
        const bool glass = refracts(batch.kind);
        const bool live = batch.kind == Kind::prop || batch.kind == Kind::actor;
        if ((glass && !batch.crowd) || (batch.crowd && ((!glass && !live) ||
                batch.crowd > scene.crowd_count || !batch.instance_count))) {
            fail(name + " has an invalid crowd");
        }
        // Only the fixed scenery fades without an opaque range.
        if (batch.fade_crowd && ((!live && batch.kind != Kind::orb) || (!batch.crowd && (batch.kind != Kind::prop || batch.translucent)) ||
            batch.fade_crowd == batch.crowd || batch.fade_crowd > scene.crowd_count))
            fail(name + " has an invalid fade range");
        if (std::ranges::max(batch.textures) >= scene.images.size()) {
            fail(name + " uses a missing texture (unused slots must hold a valid index)");
        }
        if (batch.kind == Kind::particle) {
            if (next_particle >= particle_count || batch.crowd || batch.first_instance ||
                batch.index_count != 6 || batch.instance_count != max_quads)
                fail(name + " is not a valid particle quad");
            const auto index = batch.textures[0];
            const auto& image = scene.images[index];
            if (image.layers != 1 || image.volume != particle_textures[next_particle].volume ||
                !std::ranges::all_of(batch.textures, [index](auto slot) { return slot == index; }))
                fail(name + " uses the wrong particle sampler dimension or slots");
            ++next_particle;
            continue;
        }
        if (batch.kind == Kind::effect) {
            if (next_effect >= catalog.meshes.size() || batch.first_instance ||
                batch.instance_count != mission::kMaxEffectInstances || batch.weapon || batch.crowd ||
                batch.fade_crowd || batch.index_count < 3 || batch.index_count > 65535 || batch.index_count % 3)
                fail(name + " is not a valid effect mesh");
            const auto& model = catalog.meshes[next_effect++];
            if (!model.vertices || model.vertices > 8192 || model.indices != batch.index_count ||
                model.texture >= catalog.mesh_textures.size())
                fail(name + " does not match its effect mesh catalog entry");
            const auto slot = batch.textures[0];
            const auto& image = scene.images[slot];
            const auto& texture = catalog.mesh_textures[model.texture];
            if (image.layers != 1 || image.volume || image.depth != 1 ||
                texture.volume || texture.depth != 1 || (texture.format != 18 && texture.format != 20) ||
                image.width != texture.width || image.height != texture.height ||
                !std::ranges::all_of(batch.textures, [slot](auto index) { return index == slot; }))
                fail(name + " uses the wrong effect mesh texture");
            continue;
        }
        for (std::size_t slot = 0; slot < material_slots; ++slot) {
            const auto& image = scene.images[batch.textures[slot]];
            const bool orb = batch.kind == Kind::orb;
            const bool volume = (orb || batch.kind == Kind::ryvius) && (slot == 1 || slot == 2);
            if (image.volume != volume || image.layers != (glass && !volume ? 6u : 1u) ||
                (!orb && image.depth != (volume ? (slot == 1 ? 8u : 4u) : 1u)))
                fail(name + " uses the wrong sampler dimension");
        }
    }
    if (next_particle != particle_count) fail("incomplete particle material table");
    if (next_effect != catalog.meshes.size()) fail("incomplete effect mesh table");
}

#define N3_VK_INSTANCE_FUNCTIONS(X)              \
    X(vkCreateDevice)                            \
    X(vkDestroyInstance)                         \
    X(vkEnumerateDeviceExtensionProperties)      \
    X(vkEnumeratePhysicalDevices)                \
    X(vkGetDeviceProcAddr)                       \
    X(vkGetPhysicalDeviceFeatures2)              \
    X(vkGetPhysicalDeviceFormatProperties)       \
    X(vkGetPhysicalDeviceImageFormatProperties)  \
    X(vkGetPhysicalDeviceMemoryProperties)       \
    X(vkGetPhysicalDeviceProperties2)            \
    X(vkGetPhysicalDeviceQueueFamilyProperties)

#define N3_VK_SURFACE_FUNCTIONS(X)               \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR)      \
    X(vkGetPhysicalDeviceSurfaceSupportKHR)

#define N3_VK_DEVICE_FUNCTIONS(X)  \
    X(vkAllocateCommandBuffers)    \
    X(vkAllocateDescriptorSets)    \
    X(vkAllocateMemory)            \
    X(vkBeginCommandBuffer)        \
    X(vkBindBufferMemory)          \
    X(vkBindImageMemory)           \
    X(vkCmdBeginRendering)         \
    X(vkCmdBindDescriptorSets)     \
    X(vkCmdBindIndexBuffer)        \
    X(vkCmdBindPipeline)           \
    X(vkCmdBindVertexBuffers)      \
    X(vkCmdBlitImage)              \
    X(vkCmdCopyBuffer)             \
    X(vkCmdCopyImage)              \
    X(vkCmdCopyBufferToImage)      \
    X(vkCmdCopyImageToBuffer)      \
    X(vkCmdDraw)                   \
    X(vkCmdDrawIndexed)            \
    X(vkCmdEndRendering)           \
    X(vkCmdPipelineBarrier2)       \
    X(vkCmdPushConstants)          \
    X(vkCmdResetQueryPool)         \
    X(vkCmdSetCullMode)            \
    X(vkCmdWriteTimestamp2)        \
    X(vkCreateBuffer)              \
    X(vkCreateCommandPool)         \
    X(vkCreateDescriptorPool)      \
    X(vkCreateDescriptorSetLayout) \
    X(vkCreateFence)               \
    X(vkCreateGraphicsPipelines)   \
    X(vkCreateImage)               \
    X(vkCreateImageView)           \
    X(vkCreatePipelineLayout)      \
    X(vkCreateQueryPool)           \
    X(vkCreateSampler)             \
    X(vkCreateSemaphore)           \
    X(vkCreateShaderModule)        \
    X(vkDestroyBuffer)             \
    X(vkDestroyCommandPool)        \
    X(vkDestroyDescriptorPool)     \
    X(vkDestroyDescriptorSetLayout) \
    X(vkDestroyDevice)             \
    X(vkDestroyFence)              \
    X(vkDestroyImage)              \
    X(vkDestroyImageView)          \
    X(vkDestroyPipeline)           \
    X(vkDestroyPipelineLayout)     \
    X(vkDestroyQueryPool)          \
    X(vkDestroySampler)            \
    X(vkDestroySemaphore)          \
    X(vkDestroyShaderModule)       \
    X(vkDeviceWaitIdle)            \
    X(vkEndCommandBuffer)          \
    X(vkFreeMemory)                \
    X(vkGetBufferMemoryRequirements) \
    X(vkGetDeviceQueue)            \
    X(vkGetFenceStatus)            \
    X(vkGetImageMemoryRequirements) \
    X(vkGetQueryPoolResults)       \
    X(vkMapMemory)                 \
    X(vkQueueSubmit2)              \
    X(vkResetCommandPool)          \
    X(vkResetFences)               \
    X(vkUpdateDescriptorSets)      \
    X(vkWaitForFences)

#define N3_VK_SWAPCHAIN_FUNCTIONS(X) \
    X(vkAcquireNextImageKHR)         \
    X(vkCreateSwapchainKHR)          \
    X(vkDestroySwapchainKHR)         \
    X(vkGetSwapchainImagesKHR)       \
    X(vkQueuePresentKHR)

struct Api {
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr{};
#define N3_VK_DECLARE(name) PFN_##name name{};
    N3_VK_INSTANCE_FUNCTIONS(N3_VK_DECLARE)
    N3_VK_SURFACE_FUNCTIONS(N3_VK_DECLARE)
    N3_VK_DEVICE_FUNCTIONS(N3_VK_DECLARE)
    N3_VK_SWAPCHAIN_FUNCTIONS(N3_VK_DECLARE)
#undef N3_VK_DECLARE
};

struct Buffer {
    VkBuffer handle{};
    VkDeviceMemory memory{};
    void* mapped{};
};

struct Target {
    VkImage image{};
    VkDeviceMemory memory{};
    VkImageView view{};
};

struct Texture {
    VkImage image{};
    VkImageView view{};
    std::uint32_t levels{};
};

// On a borrowed device only the upload needs the pool, commands and fence; the
// command buffers given to record() are never stored.
struct FrameSlot {
    VkCommandPool pool{};
    VkCommandBuffer commands{};
    VkFence done{};
    VkSemaphore acquired{};
    Buffer frame_data;
    VkDescriptorSet set{};
    std::uint32_t strips{}, weapon{};
    bool draw_player{};
    std::vector<InstanceRange> visible_static;  // Reused for each pass in this slot.
    std::vector<std::size_t> visible_water;
    float water_height{};
    std::uint64_t timed_recording{};  // Zero before the first.
};

struct MaterialPush {
    std::uint32_t kind{}, flags{};
    float opacity{1.f}, specular_power{};
    PlacedLight light{};
    bool operator==(const MaterialPush&) const = default;
};
static_assert(offsetof(MaterialPush, light) == 16 && sizeof(MaterialPush) == 80);
static_assert(offsetof(ExtraPush, values) == 16 && sizeof(ExtraPush) == sizeof(MaterialPush));

struct DrawCall {
    Kind kind;
    std::uint32_t first_index, index_count, first_instance, instance_count;
    std::uint32_t cull;  // One-based bounds index. Zero uses the original draw.
    VkDescriptorSet material;
    std::uint32_t weapon, crowd;
    std::array<Vec4, 2> box{};  // Centre and half extents of a live prop. W of the second marks it.
    bool fading{}, translucent{}, shadowless{};
    bool shadow_only{};  // The colour of an orb comes from orb_draws.
    float opacity{1.f}, specular_power{};
    bool normal_map{};
    Finish finish{};
    PlacedLight light{};
    bool particle_volume{};
    bool casts_shadow() const noexcept { return !shadowless && (kind == Kind::prop || kind == Kind::actor); }
    MaterialPush push() const noexcept {
        const auto flags = (translucent ? 1u : 0u) | (normal_map ? 2u : 0u) |
                           (static_cast<std::uint32_t>(finish) << 2);
        return {static_cast<std::uint32_t>(kind), flags, opacity, specular_power, light};
    }
};

// Start with the heavy static scenes. Below this budget the whole scene
// keeps its original draw path, including the reference opening.
constexpr std::uint64_t cull_scene_triangles = 2'000'000;
constexpr std::uint64_t cull_batch_triangles = 2'048;
constexpr std::uint32_t triangles_per_box = 128;
constexpr std::uint32_t max_instances_per_box = 16;
constexpr std::size_t max_gaps_per_batch = 7;
constexpr std::size_t max_extra_draws = 64;

// Bound the arithmetic to a range where four float products and their sum
// cannot overflow. Exceptional inputs keep the original draw.
constexpr double cull_input_limit = 0x1p60;
constexpr float infinite_bound = std::numeric_limits<float>::infinity();
constexpr double cull_roundoff = 16.0 * std::numeric_limits<float>::epsilon();
constexpr double cull_flush_guard = 32.0 * std::numeric_limits<float>::min() * cull_input_limit;

struct Bounds {
    std::array<float, 3> min{infinite_bound, infinite_bound, infinite_bound};
    std::array<float, 3> max{-infinite_bound, -infinite_bound, -infinite_bound};

    void include(const Bounds& other) {
        for (unsigned axis = 0; axis < 3; ++axis) {
            min[axis] = std::min(min[axis], other.min[axis]);
            max[axis] = std::max(max[axis], other.max[axis]);
        }
    }
};

struct WaterSurface {
    DrawCall draw;
    Bounds bounds;
    float height;
};

struct CullBatch {
    Bounds bounds;
    std::size_t first_box{}, box_count{};
    std::uint32_t instances_per_box{}, draw_index{};
};

struct CullGap {
    std::uint64_t triangles;
    std::uint32_t batch, first, end;  // One-based cull index and a half-open instance interval.
};

bool gap_in_draw_order(const CullGap& a, const CullGap& b) {
    return a.batch == b.batch ? a.first < b.first : a.batch < b.batch;
}

bool better_gap(const CullGap& a, const CullGap& b) {
    return a.triangles == b.triangles ? gap_in_draw_order(a, b) : a.triangles > b.triangles;
}

template<std::size_t Capacity>
struct CullGaps {
    std::array<CullGap, Capacity> heap;
    std::size_t size{};

    void add(const CullGap& gap) {
        // With better_gap as the comparator, the worst retained gap is at the root.
        if (size == heap.size()) {
            if (!better_gap(gap, heap.front())) return;
            std::pop_heap(heap.begin(), heap.end(), better_gap);
            heap.back() = gap;
        } else {
            heap[size++] = gap;
        }
        std::push_heap(heap.begin(), heap.begin() + size, better_gap);
    }

    std::span<CullGap> gaps() { return std::span(heap).first(size); }
};

bool safe_cull_input(float value) { return std::abs(value) <= cull_input_limit; }

std::optional<Bounds> instance_bounds(const Bounds& mesh, const Mat4& model) {
    // The color shader uses xyz and a new w=1. The shadow shader preserves
    // the model result's w, so share bounds only for affine placements.
    if (model[3] != 0.f || model[7] != 0.f || model[11] != 0.f || model[15] != 1.f ||
        !std::ranges::all_of(model, safe_cull_input)) return std::nullopt;
    Bounds world;
    for (unsigned row = 0; row < 3; ++row) {
        double lower = model[12 + row], upper = lower, magnitude = std::abs(lower);
        for (unsigned axis = 0; axis < 3; ++axis) {
            const double coefficient = model[4 * axis + row];
            const double a = coefficient * mesh.min[axis], b = coefficient * mesh.max[axis];
            lower += std::min(a, b);
            upper += std::max(a, b);
            magnitude += std::max(std::abs(a), std::abs(b));
        }
        const double pad = cull_roundoff * magnitude + cull_flush_guard;
        if (lower - pad <= -cull_input_limit || upper + pad >= cull_input_limit) return std::nullopt;
        world.min[row] = std::nextafter(static_cast<float>(lower - pad), -infinite_bound);
        world.max[row] = std::nextafter(static_cast<float>(upper + pad), infinite_bound);
    }
    return world;
}

struct ClipPlane {
    std::array<double, 4> equation, magnitude;
};
using ClipVolume = std::array<ClipPlane, 6>;
constexpr unsigned clip_planes = (1u << std::tuple_size_v<ClipVolume>) - 1;
constexpr unsigned outside_clip = clip_planes + 1;

std::optional<ClipVolume> clip_volume(const Mat4& matrix) {
    if (!std::ranges::all_of(matrix, safe_cull_input)) return std::nullopt;
    const auto plane = [&](unsigned row, double sign, bool with_w = true) {
        ClipPlane result;
        for (unsigned column = 0; column < 4; ++column) {
            const double h = matrix[4 * column + row];
            const double w = with_w ? matrix[4 * column + 3] : 0.;
            result.equation[column] = w + sign * h;
            // Keep the operands' magnitudes even when their sum cancels.
            result.magnitude[column] = std::abs(w) + std::abs(h);
        }
        return result;
    };
    return ClipVolume{plane(0, 1), plane(0, -1), plane(1, 1), plane(1, -1),
                      plane(2, 1, false), plane(2, -1)};  // Vulkan: -w..w, -w..w, 0..w.
}

// Return the planes that still cross the box. Sub-boxes only need to test
// those planes; a strict outside result requires room for shader rounding.
unsigned clipped_planes(const Bounds& bounds, const ClipVolume& volume, unsigned planes) {
    for (unsigned pending = planes; pending; pending &= pending - 1) {
        const auto index = std::countr_zero(pending);
        const auto& plane = volume[index];
        double lower = plane.equation[3], upper = lower, magnitude = plane.magnitude[3];
        for (unsigned axis = 0; axis < 3; ++axis) {
            const double lo = bounds.min[axis], hi = bounds.max[axis];
            const double coefficient = plane.equation[axis];
            lower += coefficient * (coefficient < 0 ? hi : lo);
            upper += coefficient * (coefficient < 0 ? lo : hi);
            magnitude += plane.magnitude[axis] * std::max(std::abs(lo), std::abs(hi));
        }
        const double pad = cull_roundoff * magnitude + cull_flush_guard;
        if (upper < -pad) return outside_clip;
        if (lower > pad) planes &= ~(1u << index);
    }
    return planes;
}

// The oriented box of one live prop, against the same planes.
bool reaches(const std::array<Vec4, 2>& box, const Mat4& model, const ClipVolume& volume) {
    std::array<double, 3> centre;
    for (unsigned row = 0; row < 3; ++row)
        centre[row] = double(model[row]) * box[0][0] + double(model[4 + row]) * box[0][1] +
                      double(model[8 + row]) * box[0][2] + model[12 + row];
    return std::ranges::none_of(volume, [&](const ClipPlane& plane) {
        const auto& p = plane.equation;
        double extent = 0, magnitude = plane.magnitude[3];
        for (unsigned axis = 0; axis < 3; ++axis) {
            extent += box[1][axis] * std::abs(p[0] * model[4 * axis] + p[1] * model[4 * axis + 1] +
                                              p[2] * model[4 * axis + 2]);
            magnitude += plane.magnitude[axis] * std::abs(centre[axis]);
        }
        return p[0] * centre[0] + p[1] * centre[1] + p[2] * centre[2] + p[3] + extent <
               -1e-5 * (magnitude + extent);
    });
}

// Take the next run of instances that reach the image. Only a gap worth an
// extra draw ends a run.
InstanceRange next_visible(const DrawCall& call, std::span<const Mat4> placements, const ClipVolume& volume,
                           InstanceRange& rest) {
    const std::uint64_t triangles = call.index_count / 3;
    const auto end = rest.first + rest.count;
    InstanceRange run{};
    auto i = rest.first;
    while (i < end) {
        const auto at = i++;
        if (reaches(call.box, placements[at], volume)) {
            if (!run.count) run.first = at;
            run.count = i - run.first;
        } else if (run.count && (i - run.first - run.count) * triangles >= cull_batch_triangles) {
            break;
        }
    }
    rest = {i, end - i};
    return run;
}

enum class Pass { shadow, reflection, alpha, opaque, solid, ocean, trail, add, waterglass, ryvius, orb, orb_layer };
enum class EffectDepth { disabled, enabled };
constexpr std::array effect_passes{Pass::alpha, Pass::trail, Pass::add};  // ParticleBlend order.
// Authored by a rigid effect, or left behind for rain by a subtractive one.
constexpr std::array effect_reversed{ParticleBlend::reverse_scaled, ParticleBlend::reverse_attenuated};
constexpr auto effect_blends = static_cast<std::size_t>(ParticleBlend::unsupported);
enum class Layer { shadow, reflection, scene, backdrop, translucent };

struct HistoryFrame {
    HistoryKey key{};
    HistoryReport report{};
    bool readable{};
};

// The full-screen passes keep their own previous image. The first
// image of a step copies the last one of the step before, and the second copies
// the first. The rest of the step reuses that copy. A lost step or a cut does
// not drop them, since the weight follows the clock of the copied image.
struct StepClock {
    std::uint32_t tick{};
    float age{};
};
struct EchoFrame {
    StepClock now{};
    float steps{};  // From the image that was copied to this one.
    bool copy{}, readable{};
};
constexpr float max_echo_steps = 4.f;  // An image older than 100 ms is not a trail.

constexpr std::uint32_t bloom_rows = 180;  // The original reduces 1280x720 to 320x180.

// Match the push constant blocks of screen.frag, glow.frag and output.frag.
struct ScreenPush {
    std::array<float, 4> colour, mask;
    std::array<float, 2> shift{};
    float scale{1.f}, steps{1.f}, wobble{};
    std::uint32_t effect{};
};
struct GlowPush {
    std::array<float, 2> stride{};
    float threshold{}, slope{};
    std::uint32_t taps{};
};
struct OutputPush {
    std::array<float, 3> add{};
    float scene{};
    std::array<float, 2> glow{}, centre{};
    float phase{};
    std::uint32_t blur{};
};
// Clip depths of the planes of focus.frag. Two and minus one cover no sample.
struct FocusPush {
    std::array<float, 4> far_planes;
    std::array<float, 2> near_planes;
};
constexpr std::uint32_t screen_push_bytes = 64;

// The shader raises the weight, which changes per pixel. Everything else is
// taken to the elapsed steps here: n images in a step add up to one original pass.
ScreenPush screen_push(const mission::ScreenEffect& effect, double tick, float steps) {
    ScreenPush push{effect.colour, effect.mask};
    push.effect = static_cast<std::uint32_t>(effect.pass);
    switch (effect.pass) {
    case mission::ScreenPass::vignette:
        push.wobble = static_cast<float>(1. + .2 * std::sin(2. * tick));
        return push;
    case mission::ScreenPass::zoom:
        push.scale = std::pow(effect.scale, steps);
        for (unsigned i = 0; i < 2; ++i)
            push.shift[i] = effect.jitter[i] *
                (effect.scale < 1.f ? (1.f - push.scale) / (1.f - effect.scale) : steps);
        break;
    case mission::ScreenPass::spiral: {
        const double t = .05 * tick;
        push.shift = {static_cast<float>(std::sin(.5 * t) * std::sin(t)),
                      static_cast<float>(std::cos(.5 * t) * std::sin(t))};
        break;
    }
    case mission::ScreenPass::echo:
    case mission::ScreenPass::echo_edge:
        push.scale = 1.f / static_cast<float>(effect.side);
        push.shift = {(static_cast<float>(effect.cell % effect.side) + .5f) * push.scale - .5f,
                      (static_cast<float>(effect.cell / effect.side) + .5f) * push.scale - .5f};
        break;
    }
    push.steps = steps;
    for (unsigned i = 0; i < 3; ++i) push.colour[i] = std::pow(std::max(effect.colour[i], 0.f), steps);
    return push;
}

OutputPush output_push(const mission::Screen& screen, float age) {
    const auto& bloom = screen.bloom;
    OutputPush push{bloom.add, bloom.scene, {bloom.glow, bloom.highlight}};
    push.blur = screen.blur;
    if (push.blur) {
        const double t = (screen.blur_tick + double{age}) * (push.blur == 8 ? .05 : .04);
        push.centre = {static_cast<float>(.25 * std::sin(t / 10.) * std::sin(t / 5.)),
                       static_cast<float>(.25 * std::cos(t / 10.) * std::sin(t / 5.))};
        push.phase = static_cast<float>(std::fmod(.2 * t, 1.));
    }
    return push;
}

FocusPush focus_push(const mission::Focus& focus, const Mat4& m) {
    // The clip W is the view distance, and Z / W = a + b / W for any point.
    const double a = double{m[2]} * m[3] + double{m[6]} * m[7] + double{m[10]} * m[11];
    const double b = m[14] - a * m[15];
    const auto plane = [&](double distance, float outside) {
        const double depth = a + b / distance;
        return distance > 0. && depth >= 0. && depth <= 1. ? static_cast<float>(depth) : outside;
    };
    FocusPush push;
    for (unsigned i = 0; i < 4; ++i)
        push.far_planes[i] = plane(double{focus.distance} + focus.far_edge + .25 * (i + 1) * focus.far_step, 2.f);
    for (unsigned i = 0; i < 2; ++i)
        push.near_planes[i] = plane(double{focus.distance} - focus.near_edge - .5 * (i + 1) * focus.near_step, -1.f);
    return push;
}

VkImageMemoryBarrier2 image_barrier(VkImage image, VkImageAspectFlags aspect,
                                    VkImageLayout from, VkImageLayout to,
                                    VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                                    VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access,
                                    std::uint32_t first_level = 0,
                                    std::uint32_t level_count = VK_REMAINING_MIP_LEVELS) {
    auto barrier = make<VkImageMemoryBarrier2>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2);
    barrier.srcStageMask = src_stage;
    barrier.srcAccessMask = src_access;
    barrier.dstStageMask = dst_stage;
    barrier.dstAccessMask = dst_access;
    barrier.oldLayout = from;
    barrier.newLayout = to;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {aspect, first_level, level_count, 0, VK_REMAINING_ARRAY_LAYERS};
    return barrier;
}

VkOffset3D corner(std::uint32_t width, std::uint32_t height) {
    return {static_cast<std::int32_t>(width), static_cast<std::int32_t>(height), 1};
}

VkImageBlit whole_blit(std::uint32_t src_level, VkOffset3D src, std::uint32_t dst_level, VkOffset3D dst) {
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, src_level, 0, 1};
    blit.srcOffsets[1] = src;
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dst_level, 0, 1};
    blit.dstOffsets[1] = dst;
    return blit;
}

}  // namespace

// Handles live here from the moment they are created: if initialization throws,
// the destructor releases whatever exists. Vulkan ignores null handles.
struct Renderer::Impl : Api {
    std::uint32_t width{}, height{};
    SDL_SharedObject* loader{};
    bool sdl_loader{};
    std::string description;

    bool borrowed{};  // The instance, device and queue belong to someone else.
    VkInstance instance{};
    VkSurfaceKHR surface{};
    SDL_Window* desktop{};
    VkPhysicalDevice physical{};
    VkPhysicalDeviceMemoryProperties memory_properties{};
    float anisotropy{};  // Zero when unsupported.
    std::uint32_t max_image_size{}, max_storage_buffer_range{};
    VkDeviceSize max_buffer_size{};
    std::uint32_t queue_family{};
    VkDevice device{};
    VkQueue queue{};

    std::vector<FrameSlot> slots;
    std::uint32_t next_slot{};
    std::uint64_t split_triangles{};  // Standalone visibility diagnostic only.
    std::uint32_t unit_capacity{};  // Matrices that fit after FrameData in every slot.
    std::uint32_t instance_capacity{};
    std::size_t crowd_count{};

    // One copy is enough: barriers order consecutive frames on the single queue.
    // The scene draws into `multisampled` and `depth`; `color` receives the 1x resolve.
    // Water and refractive bodies share the intermediate resolve.
    Target multisampled, depth, color, shadow, backdrop;
    Target reflection, reflection_depth, history_image;
    Target settled;  // The scene before its effects, for the blades. Only with a particle pack.
    VkSampler texture_sampler{}, shadow_sampler{}, backdrop_sampler{}, wave_sampler{}, particle_sampler{};
    std::array<VkSampler, 6> mesh_samplers{};  // Slot order of mesh_color() in scene.frag.
    VkSampler history_sampler{};
    bool has_history_materials{};
    VkImageLayout color_layout{VK_IMAGE_LAYOUT_UNDEFINED};
    HistoryKey last_history_key{};
    HistoryReport last_history_report{};
    bool history_readable{};
    // Per slot: start, end of the scene, end of the screen passes. Null when not timed.
    static constexpr std::uint32_t timer_marks = 3;
    VkQueryPool timer{};
    double timer_period{};
    std::uint64_t timer_mask{}, recordings{};
    GpuTime last_gpu_time{};
    // Full-screen passes. All null when they could not be created: the resolved
    // scene is then the result, since they must never cost the scene itself.
    Target echo_image, displayed;
    std::array<VkDescriptorImageInfo, 2> waves{};  // Of the two special mode blurs.
    std::array<Target, 2> glow;
    VkExtent2D glow_extent{};
    std::optional<StepClock> echo_clock, last_image;
    VkDescriptorSetLayout screen_layout{};
    VkDescriptorPool screen_pool{};
    VkPipelineLayout screen_pipeline_layout{};
    VkPipeline screen_pipeline{}, glow_pipeline{}, output_pipeline{};
    VkDescriptorSet screen_set{}, reduce_set{};
    std::array<VkDescriptorSet, 2> glow_sets{}, output_sets{};  // By source, by blur.
    // Depth of field. A null pipeline leaves only this pass out.
    bool depth_sampled{};
    Target lit;
    VkPipeline focus_pipeline{};
    std::array<VkDescriptorSet, 2> focus_sets{}, blur_sets{};  // From `lit` or `displayed`, by blur.
    Buffer staging, geometry, readback;
    VkDeviceSize index_offset{}, instance_offset{};
    std::vector<Texture> textures;
    std::vector<VkDeviceMemory> texture_blocks;

    VkDescriptorSetLayout frame_layout{}, material_layout{};
    VkDescriptorPool descriptor_pool{};
    VkPipelineLayout pipeline_layout{};
    std::vector<VkShaderModule> shaders;
    VkPipeline shadow_pipeline{}, alpha_pipeline{}, opaque_pipeline{}, trail_pipeline{};
    VkPipeline add_pipeline{}, volume_alpha_pipeline{}, volume_additive_pipeline{}, volume_add_pipeline{};
    std::array<std::array<VkPipeline, mission::kExtendedBlendCount>, 2> particle_variants{};
    VkPipeline glass_pipeline{}, ryvius_pipeline{}, ocean_pipeline{}, reflection_pipeline{};
    DrawCall glass_draw{}, ryvius_draw{};  // One instanced batch per refractive material.
    std::vector<DrawCall> orb_draws;                 // Of the epilogues, with their fading ranges.
    std::array<VkPipeline, 2> orb_pipelines{};       // Opaque, and over the scene.
    DrawCall trail_draw{};
    std::vector<DrawCall> draws;
    std::vector<DrawCall> particle_draws;  // Descriptor sets in particle pack order.
    std::vector<DrawCall> mesh_draws;      // Draws in effect model catalog order.
    std::array<std::array<VkPipeline, effect_blends>, 2> mesh_pipelines{};
    std::array<VkPipeline, 2> solid_pipelines{};  // Rigid effects of the opaque list, by EffectDepth.
    // Marks and extras: by volume and blend, and the stones, which write depth.
    std::array<std::array<VkPipeline, extra_blends.size()>, 2> extra_pipelines{};
    VkPipeline stone_pipeline{};
    VkDescriptorSet shaft_set{};  // Its four textures.
    std::array<VkPipeline, 2> liquid_pipelines{};  // ExtraShape::water and liquid. Null leaves only them out.
    // Points of the wind orbs. Thousands of large squares, so they have an image of
    // their own, smaller than the scene and with one sample. The last one tells whether
    // all of it could be created.
    Target cloud;
    VkExtent2D cloud_extent{};
    std::array<std::uint32_t, 2> cloud_points{};
    VkDescriptorSetLayout cloud_layout{};
    VkDescriptorPool cloud_pool{};
    VkDescriptorSet cloud_set{};
    VkPipelineLayout cloud_pipeline_layout{};
    std::array<VkPipeline, 2> cloud_pipelines{};  // Over all of the image, and over a quarter.
    VkPipeline cloud_compose_pipeline{};
    bool cloud_halved{};
    // Lens flare, over the resolved scene. A null pipeline leaves only it out.
    VkDescriptorSetLayout flare_layout{};
    VkDescriptorPool flare_pool{};
    VkDescriptorSet flare_set{};
    VkPipelineLayout flare_pipeline_layout{};
    VkPipeline flare_pipeline{};
    std::size_t first_translucent{};
    std::vector<WaterSurface> water;
    std::vector<CullBatch> cull_batches;
    std::vector<Bounds> cull_boxes;

    VkSwapchainKHR swapchain{};
    bool swapchain_stale{true};
    VkExtent2D swapchain_extent{};
    std::vector<VkImage> swapchain_images;
    std::vector<VkSemaphore> rendered;  // One per swapchain image: presentation holds them.

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    ~Impl() {
        if (device) {
            if (!borrowed) vkDeviceWaitIdle(device);  // A lender has already drained its work.
            for (VkSemaphore semaphore : rendered) vkDestroySemaphore(device, semaphore, nullptr);
            if (swapchain) vkDestroySwapchainKHR(device, swapchain, nullptr);
            for (VkPipeline pipeline : {shadow_pipeline, alpha_pipeline, opaque_pipeline, trail_pipeline,
                                        glass_pipeline, ryvius_pipeline, ocean_pipeline, reflection_pipeline,
                                        add_pipeline, volume_alpha_pipeline, volume_additive_pipeline, volume_add_pipeline}) {
                vkDestroyPipeline(device, pipeline, nullptr);
            }
            for (const auto& variants : particle_variants)
                for (VkPipeline pipeline : variants) vkDestroyPipeline(device, pipeline, nullptr);
            for (const auto pipeline : solid_pipelines) vkDestroyPipeline(device, pipeline, nullptr);
            for (const auto& variants : mesh_pipelines)
                for (VkPipeline pipeline : variants)
                    if (pipeline) vkDestroyPipeline(device, pipeline, nullptr);
            for (const auto& variants : extra_pipelines)
                for (VkPipeline pipeline : variants) vkDestroyPipeline(device, pipeline, nullptr);
            vkDestroyPipeline(device, stone_pipeline, nullptr);
            for (const auto& pair : {orb_pipelines, liquid_pipelines})
                for (VkPipeline pipeline : pair) vkDestroyPipeline(device, pipeline, nullptr);
            destroy_clouds();
            destroy_flare();
            destroy_screen();
            if (timer) vkDestroyQueryPool(device, timer, nullptr);
            for (VkShaderModule module : shaders) vkDestroyShaderModule(device, module, nullptr);
            vkDestroyPipelineLayout(device, pipeline_layout, nullptr);
            vkDestroyDescriptorPool(device, descriptor_pool, nullptr);
            vkDestroyDescriptorSetLayout(device, material_layout, nullptr);
            vkDestroyDescriptorSetLayout(device, frame_layout, nullptr);
            for (const Texture& texture : textures) {
                vkDestroyImageView(device, texture.view, nullptr);
                vkDestroyImage(device, texture.image, nullptr);
            }
            for (VkDeviceMemory block : texture_blocks) vkFreeMemory(device, block, nullptr);
            vkDestroySampler(device, texture_sampler, nullptr);
            vkDestroySampler(device, particle_sampler, nullptr);
            for (const auto sampler : mesh_samplers) vkDestroySampler(device, sampler, nullptr);
            vkDestroySampler(device, shadow_sampler, nullptr);
            vkDestroySampler(device, backdrop_sampler, nullptr);
            vkDestroySampler(device, wave_sampler, nullptr);
            vkDestroySampler(device, history_sampler, nullptr);
            for (Target* target : {&multisampled, &depth, &color, &shadow, &backdrop,
                                   &reflection, &reflection_depth, &history_image, &settled}) destroy(*target);
            for (Buffer* buffer : {&staging, &geometry, &readback}) destroy(*buffer);
            for (FrameSlot& slot : slots) {
                destroy(slot.frame_data);
                vkDestroySemaphore(device, slot.acquired, nullptr);
                destroy_commands(slot);
            }
            if (!borrowed) vkDestroyDevice(device, nullptr);
        }
        if (surface) SDL_Vulkan_DestroySurface(instance, surface, nullptr);
        if (instance && vkDestroyInstance && !borrowed) vkDestroyInstance(instance, nullptr);
        if (sdl_loader) SDL_Vulkan_UnloadLibrary();
        if (loader) SDL_UnloadObject(loader);
    }

    void init(SDL_Window* window, const std::filesystem::path& shader_directory, const Scene& scene) {
        desktop = window;
        create_instance(window);
        choose_device();
        create_device();
        create_resources(frames_in_flight, shader_directory, scene);
        if (surface) create_swapchain();
    }

    void init(const BorrowedDevice& lender, const std::filesystem::path& shader_directory, const Scene& scene) {
        adopt(lender);
        create_resources(lender.frame_slots, shader_directory, scene, &lender);
        destroy_commands(slots.front());
        queue = VK_NULL_HANDLE;  // The loan of the queue ends with the constructor.
        if (lender.timed) create_timer();
    }

    // Only a measurement: without it the scene is drawn all the same.
    void create_timer() {
        std::uint32_t count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
        const auto bits = queue_family < count ? families[queue_family].timestampValidBits : 0;
        if (!bits) return;
        timer_mask = ~std::uint64_t{} >> (64 - bits);
        auto properties = make<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
        vkGetPhysicalDeviceProperties2(physical, &properties);
        timer_period = properties.properties.limits.timestampPeriod;
        auto info = make<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = timer_marks * static_cast<std::uint32_t>(slots.size());
        if (vkCreateQueryPool(device, &info, nullptr, &timer) != VK_SUCCESS) timer = VK_NULL_HANDLE;
    }

    void create_resources(std::uint32_t slot_count, const std::filesystem::path& shader_directory,
                          const Scene& scene, const BorrowedDevice* lender = nullptr) {
        validate(scene);
        if (width == 0 || height == 0) fail("the render size is empty");
        create_slots(slot_count, scene);
        const bool has_water = std::ranges::any_of(scene.batches, [](const Batch& b) {
            return b.kind == Kind::water && b.index_count && b.instance_count;
        });
        const bool has_refraction = std::ranges::any_of(scene.batches, [](const Batch& b) {
            return refracts(b.kind);
        });
        has_history_materials = scene.particle_pack &&
            std::ranges::any_of(scene.profile.particles.families, [](const mission::ParticleFamily& family) {
                return family.history_mask != 0;
            });
        create_targets(has_water, has_refraction);
        if (scene.profile.key && scene.particle_pack)
            create_target(settled, color_format, {width, height},
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        create_samplers(has_water, has_refraction,
                        scene.particle_pack && !scene.profile.particles.textures.empty(),
                        !scene.profile.particles.meshes.empty());
        create_textures(scene.images, scene.environment_cubes);
        upload(scene, lender);
        create_descriptors(scene);
        for (auto& slot : slots) slot.visible_water.reserve(water.size());
        create_culling(scene);
        create_pipelines(shader_directory, has_weather(scene));
        if (scene.profile.key && scene.particle_pack) {
            try {
                create_extras(shader_directory);
            } catch (const std::exception& error) {
                std::fprintf(stderr, "Marks, ribbons and sprites unavailable: %s\n", error.what());
            }
            try {
                create_liquids(shader_directory);
            } catch (const std::exception& error) {
                std::fprintf(stderr, "Water of the orbs unavailable: %s\n", error.what());
                for (auto& pipeline : liquid_pipelines) vkDestroyPipeline(device, std::exchange(pipeline, {}), nullptr);
            }
            try {
                create_clouds(shader_directory, scene);
            } catch (const std::exception& error) {
                std::fprintf(stderr, "Clouds of the wind orbs unavailable: %s\n", error.what());
                destroy_clouds();
            }
            try {
                create_flare(shader_directory, scene);
            } catch (const std::exception& error) {
                std::fprintf(stderr, "Lens flare unavailable: %s\n", error.what());
                destroy_flare();
            }
        }
        try {
            create_screen(shader_directory, scene);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "Screen effects unavailable: %s\n", error.what());
            destroy_screen();
            return;
        }
        if (!scene.profile.key) return;  // Only a mission sets the focus.
        try {
            create_focus(shader_directory);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "Depth of field unavailable: %s\n", error.what());
            vkDestroyPipeline(device, std::exchange(focus_pipeline, {}), nullptr);
            destroy(lit);
        }
    }

    // --- Device ---------------------------------------------------------------

    void load_instance_functions() {
#define N3_VK_LOAD(name)                                                               \
    name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(instance, #name));       \
    if (!name) fail(#name " is missing");
        N3_VK_INSTANCE_FUNCTIONS(N3_VK_LOAD)
        if (desktop) {
            N3_VK_SURFACE_FUNCTIONS(N3_VK_LOAD)
        }
#undef N3_VK_LOAD
    }

    // Returns the name of an entry point the device lacks, or null.
    const char* load_device_functions(VkDevice source) {
        const char* missing = nullptr;
#define N3_VK_LOAD(name)                                                       \
    name = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr(source, #name));   \
    if (!name) missing = #name;
        N3_VK_DEVICE_FUNCTIONS(N3_VK_LOAD)
        if (surface) {
            N3_VK_SWAPCHAIN_FUNCTIONS(N3_VK_LOAD)
        }
#undef N3_VK_LOAD
        return missing;
    }

    void adopt(const BorrowedDevice& lender) {
        borrowed = true;  // First of all: from here on the destructor must not touch the loan.
        if (!lender.get_instance_proc_addr || !lender.instance || !lender.physical || !lender.device ||
            lender.frame_slots == 0) {
            fail("the borrowed device is incomplete");
        }
        if ((lender.queue != VK_NULL_HANDLE) == (lender.dispatch != nullptr)) {
            fail("the borrowed device needs exactly one upload queue or dispatch callback");
        }
        vkGetInstanceProcAddr = lender.get_instance_proc_addr;
        instance = lender.instance;
        load_instance_functions();
        auto properties = make<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
        vkGetPhysicalDeviceProperties2(lender.physical, &properties);
        if (properties.properties.apiVersion < VK_API_VERSION_1_3) fail("the borrowed device is older than Vulkan 1.3");
        use_physical_device(lender.physical, lender.queue_family);
        if (const char* missing = load_device_functions(lender.device)) {
            fail(std::string(missing) + " is missing in the borrowed device");
        }
        device = lender.device;
        queue = lender.queue;
    }

    void create_instance(SDL_Window* window) {
        std::uint32_t extension_count = 0;
        const char* const* extensions = nullptr;
        if (window) {
            check_sdl(SDL_Vulkan_LoadLibrary(nullptr), "SDL_Vulkan_LoadLibrary");
            sdl_loader = true;
            vkGetInstanceProcAddr =
                reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
            extensions = SDL_Vulkan_GetInstanceExtensions(&extension_count);
            check_sdl(extensions != nullptr, "SDL_Vulkan_GetInstanceExtensions");
        } else {
            // Offscreen works without SDL_Init, so SDL's own Vulkan loader is not available.
#ifdef _WIN32
            constexpr const char* library = "vulkan-1.dll";
#else
            constexpr const char* library = "libvulkan.so.1";
#endif
            loader = SDL_LoadObject(library);
            check_sdl(loader != nullptr, "loading the Vulkan library");
            vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                SDL_LoadFunction(loader, "vkGetInstanceProcAddr"));
        }
        if (!vkGetInstanceProcAddr) fail("vkGetInstanceProcAddr is missing");
        const auto create = reinterpret_cast<PFN_vkCreateInstance>(
            vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
        if (!create) fail("vkCreateInstance is missing");

        auto application = make<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
        application.pApplicationName = "n3_vulkan_scene";
        application.apiVersion = VK_API_VERSION_1_3;
        auto info = make<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
        info.pApplicationInfo = &application;
        info.enabledExtensionCount = extension_count;
        info.ppEnabledExtensionNames = extensions;
        check(create(&info, nullptr, &instance), "vkCreateInstance");
        load_instance_functions();
        if (window) {
            check_sdl(SDL_Vulkan_CreateSurface(window, instance, nullptr, &surface),
                      "SDL_Vulkan_CreateSurface");
        }
    }

    bool has_swapchain(VkPhysicalDevice candidate) {
        const auto extensions = enumerate<VkExtensionProperties>(
            "vkEnumerateDeviceExtensionProperties", [&](std::uint32_t* count, VkExtensionProperties* out) {
                return vkEnumerateDeviceExtensionProperties(candidate, nullptr, count, out);
            });
        return std::ranges::any_of(extensions, [](const VkExtensionProperties& extension) {
            return std::strcmp(extension.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0;
        });
    }

    // Returns VK_QUEUE_FAMILY_IGNORED when no family draws (and presents, with a window).
    std::uint32_t find_queue_family(VkPhysicalDevice candidate) {
        std::uint32_t count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &count, families.data());
        for (std::uint32_t family = 0; family < count; ++family) {
            if (!(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
            VkBool32 presents = VK_TRUE;
            if (surface) {
                check(vkGetPhysicalDeviceSurfaceSupportKHR(candidate, family, surface, &presents),
                      "vkGetPhysicalDeviceSurfaceSupportKHR");
            }
            if (presents) return family;
        }
        return VK_QUEUE_FAMILY_IGNORED;
    }

    void choose_device() {
        const auto candidates = enumerate<VkPhysicalDevice>(
            "vkEnumeratePhysicalDevices", [&](std::uint32_t* count, VkPhysicalDevice* out) {
                return vkEnumeratePhysicalDevices(instance, count, out);
            });
        int best = -1;
        VkPhysicalDevice chosen{};
        std::uint32_t chosen_family = 0;
        for (VkPhysicalDevice candidate : candidates) {
            auto properties = make<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
            vkGetPhysicalDeviceProperties2(candidate, &properties);
            const VkPhysicalDeviceProperties& core = properties.properties;
            if (core.apiVersion < VK_API_VERSION_1_3) continue;
            if (surface && !has_swapchain(candidate)) continue;
            const std::uint32_t family = find_queue_family(candidate);
            if (family == VK_QUEUE_FAMILY_IGNORED) continue;

            const int rank = core.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 3
                             : core.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                             : core.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU    ? 1
                                                                                         : 0;
            if (rank <= best) continue;
            best = rank;
            chosen = candidate;
            chosen_family = family;
        }
        if (!chosen) fail("no Vulkan 1.3 device can draw to the requested output");
        use_physical_device(chosen, chosen_family);
    }

    void use_physical_device(VkPhysicalDevice chosen, std::uint32_t family) {
        physical = chosen;
        queue_family = family;
        auto driver = make<VkPhysicalDeviceDriverProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES);
        auto vulkan13 = make<VkPhysicalDeviceVulkan13Properties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES);
        driver.pNext = &vulkan13;
        auto properties = make<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
        properties.pNext = &driver;
        vkGetPhysicalDeviceProperties2(physical, &properties);
        const VkPhysicalDeviceProperties& core = properties.properties;
        auto supported = make<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
        vkGetPhysicalDeviceFeatures2(physical, &supported);
        max_image_size = core.limits.maxImageDimension2D;
        max_storage_buffer_range = core.limits.maxStorageBufferRange;
        max_buffer_size = vulkan13.maxBufferSize;
        anisotropy = supported.features.samplerAnisotropy
                         ? std::min(max_anisotropy, core.limits.maxSamplerAnisotropy)
                         : 0.0f;
        description = std::string(core.deviceName) + ", " + driver.driverName + " " + driver.driverInfo +
                      ", Vulkan " + std::to_string(VK_API_VERSION_MAJOR(core.apiVersion)) + "." +
                      std::to_string(VK_API_VERSION_MINOR(core.apiVersion)) + "." +
                      std::to_string(VK_API_VERSION_PATCH(core.apiVersion));
        vkGetPhysicalDeviceMemoryProperties(physical, &memory_properties);
    }

    void create_device() {
        auto supported = make<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
        vkGetPhysicalDeviceFeatures2(physical, &supported);

        // All four are mandatory in Vulkan 1.3. The last two cover GLSL `discard`.
        auto features13 = make<VkPhysicalDeviceVulkan13Features>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
        features13.dynamicRendering = VK_TRUE;
        features13.synchronization2 = VK_TRUE;
        features13.shaderDemoteToHelperInvocation = VK_TRUE;
        features13.shaderTerminateInvocation = VK_TRUE;
        auto features = make<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
        features.pNext = &features13;
        features.features.samplerAnisotropy = supported.features.samplerAnisotropy;
        features.features.shaderSampledImageArrayDynamicIndexing =
            supported.features.shaderSampledImageArrayDynamicIndexing;

        const float priority = 1.0f;
        auto queue_info = make<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
        queue_info.queueFamilyIndex = queue_family;
        queue_info.queueCount = 1;
        queue_info.pQueuePriorities = &priority;
        const char* const swapchain_extension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
        auto info = make<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
        info.pNext = &features;
        info.queueCreateInfoCount = 1;
        info.pQueueCreateInfos = &queue_info;
        info.enabledExtensionCount = surface ? 1 : 0;
        info.ppEnabledExtensionNames = &swapchain_extension;
        VkDevice created{};
        check(vkCreateDevice(physical, &info, nullptr, &created), "vkCreateDevice");

        // `device` is published only once every entry point the destructor needs is loaded.
        if (const char* missing = load_device_functions(created)) {
            if (vkDestroyDevice) vkDestroyDevice(created, nullptr);
            fail(std::string(missing) + " is missing");
        }
        device = created;
        vkGetDeviceQueue(device, queue_family, 0, &queue);
    }

    // --- Memory ---------------------------------------------------------------

    std::uint32_t memory_type(std::uint32_t allowed, VkMemoryPropertyFlags required,
                              VkMemoryPropertyFlags preferred = 0) const {
        for (const VkMemoryPropertyFlags wanted : {required | preferred, required}) {
            for (std::uint32_t i = 0; i < memory_properties.memoryTypeCount; ++i) {
                if ((allowed >> i & 1) != 0 &&
                    (memory_properties.memoryTypes[i].propertyFlags & wanted) == wanted) {
                    return i;
                }
            }
        }
        fail("no compatible memory type");
    }

    VkDeviceMemory allocate(VkDeviceSize size, std::uint32_t type) {
        auto info = make<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        info.allocationSize = size;
        info.memoryTypeIndex = type;
        VkDeviceMemory memory{};
        check(vkAllocateMemory(device, &info, nullptr, &memory), "vkAllocateMemory");
        return memory;
    }

    void create_buffer(Buffer& buffer, VkDeviceSize size, VkBufferUsageFlags usage,
                       VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred = 0) {
        auto info = make<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        info.size = size;
        info.usage = usage;
        check(vkCreateBuffer(device, &info, nullptr, &buffer.handle), "vkCreateBuffer");
        VkMemoryRequirements requirements;
        vkGetBufferMemoryRequirements(device, buffer.handle, &requirements);
        buffer.memory = allocate(requirements.size, memory_type(requirements.memoryTypeBits, required, preferred));
        check(vkBindBufferMemory(device, buffer.handle, buffer.memory, 0), "vkBindBufferMemory");
        if (required & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            check(vkMapMemory(device, buffer.memory, 0, VK_WHOLE_SIZE, 0, &buffer.mapped), "vkMapMemory");
        }
    }

    void destroy(Buffer& buffer) {
        vkDestroyBuffer(device, buffer.handle, nullptr);
        vkFreeMemory(device, buffer.memory, nullptr);  // Unmaps implicitly.
        buffer = {};
    }

    void destroy(Target& target) {
        vkDestroyImageView(device, target.view, nullptr);
        vkDestroyImage(device, target.image, nullptr);
        vkFreeMemory(device, target.memory, nullptr);
        target = {};
    }

    void create_image(VkImage& image, VkFormat format, VkExtent2D extent, std::uint32_t levels,
                      VkImageUsageFlags usage, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT,
                      std::uint32_t layers = 1, std::uint32_t slices = 1, bool volume = false) {
        auto info = make<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        info.imageType = volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {extent.width, extent.height, slices};
        info.mipLevels = levels;
        info.arrayLayers = layers;
        if (layers == 6) info.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        info.samples = samples;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = usage;
        check(vkCreateImage(device, &info, nullptr, &image), "vkCreateImage");
    }

    void create_view(VkImageView& view, VkImage image, VkFormat format, VkImageAspectFlags aspect,
                     std::uint32_t layers = 1, bool volume = false) {
        auto info = make<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        info.image = image;
        info.viewType = volume ? VK_IMAGE_VIEW_TYPE_3D :
                        layers == 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
        info.format = format;
        info.subresourceRange = {aspect, 0, VK_REMAINING_MIP_LEVELS, 0, layers};
        check(vkCreateImageView(device, &info, nullptr, &view), "vkCreateImageView");
    }

    void create_target(Target& target, VkFormat format, VkExtent2D extent, VkImageUsageFlags usage,
                       VkImageAspectFlags aspect, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT) {
        create_image(target.image, format, extent, 1, usage, samples);
        VkMemoryRequirements requirements;
        vkGetImageMemoryRequirements(device, target.image, &requirements);
        target.memory = allocate(requirements.size,
                                 memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT));
        check(vkBindImageMemory(device, target.image, target.memory, 0), "vkBindImageMemory");
        create_view(target.view, target.image, format, aspect);
    }

    // --- Resources ------------------------------------------------------------

    VkSemaphore create_semaphore() {
        const auto info = make<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
        VkSemaphore semaphore{};
        check(vkCreateSemaphore(device, &info, nullptr, &semaphore), "vkCreateSemaphore");
        return semaphore;
    }

    void create_commands(FrameSlot& slot) {
        auto pool = make<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
        pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pool.queueFamilyIndex = queue_family;
        check(vkCreateCommandPool(device, &pool, nullptr, &slot.pool), "vkCreateCommandPool");
        auto commands = make<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
        commands.commandPool = slot.pool;
        commands.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        commands.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(device, &commands, &slot.commands), "vkAllocateCommandBuffers");
        auto fence = make<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
        fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        check(vkCreateFence(device, &fence, nullptr, &slot.done), "vkCreateFence");
    }

    void destroy_commands(FrameSlot& slot) {
        vkDestroyFence(device, slot.done, nullptr);
        vkDestroyCommandPool(device, slot.pool, nullptr);  // Frees its command buffer.
        slot.done = VK_NULL_HANDLE;
        slot.pool = VK_NULL_HANDLE;
        slot.commands = VK_NULL_HANDLE;
    }

    // The descriptor covers only FrameData and unit matrices. Placements start
    // at this same offset, a multiple of 16, regardless of the units used this frame.
    VkDeviceSize storage_bytes() const { return sizeof(FrameData) + VkDeviceSize{unit_capacity} * sizeof(Mat4); }

    void create_slots(std::uint32_t count, const Scene& scene) {
        unit_capacity = frame_capacity(scene);
        instance_capacity = scene.instance_capacity;
        crowd_count = scene.crowd_count;
        // Both capacities are uint32_t and all byte arithmetic here is VkDeviceSize.
        const VkDeviceSize bytes = storage_bytes() + VkDeviceSize{instance_capacity} * sizeof(Mat4);
        VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (storage_bytes() > max_storage_buffer_range || bytes > max_buffer_size ||
            bytes > std::numeric_limits<std::size_t>::max()) {
            fail("the frame buffers exceed device or host limits");
        }
        if (instance_capacity) usage |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        slots.resize(count);
        for (FrameSlot& slot : slots) {
            if (!borrowed || &slot == &slots.front()) create_commands(slot);
            if (surface) slot.acquired = create_semaphore();
            create_buffer(slot.frame_data, bytes, usage,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        }
    }

    void validate_frame(const Frame& frame) const {
        const auto effects = frame.particles[3];
        if (effects && (effects > mission::kMaxEffectInstances || frame.particles[2] < max_bones ||
            frame.particles[2] - max_bones + 2ull * effects > frame.units.size()))
            fail("Invalid effect mesh records");
        std::uint32_t next_effect = 0;
        bool opaque = true;
        for (const auto& run : frame.effects_drawn) {
            if (run.opaque && !opaque) fail("An opaque effect mesh follows a blended one");
            opaque = run.opaque;
            if (run.model >= mesh_draws.size() || run.first != next_effect ||
                !run.count || run.count > effects - next_effect || run.blend >= ParticleBlend::unsupported ||
                !mesh_pipelines[0][static_cast<std::size_t>(run.blend)] ||
                run.sampling >= mission::mesh_sampling::bad_address || run.cull > EffectCull::counter_clockwise)
                fail("Invalid effect mesh draw range");
            next_effect += run.count;
        }
        if (next_effect != effects) fail("Incomplete effect mesh ranges");

        const auto quads = frame.particles[1];
        if (quads && (quads > max_quads || frame.particles[0] < max_bones ||
            frame.particles[0] - max_bones + 2ull * quads > frame.units.size()))
            fail("Invalid particle records");
        std::uint32_t first = 0;
        for (const auto& run : frame.particles_drawn) {
            if (run.texture >= particle_draws.size() || run.first != first ||
                !run.count || run.count > quads - first || run.blend >= ParticleBlend::unsupported ||
                (run.repeat_history && !run.history))
                fail("Invalid particle draw range");
            if (particle_draws[run.texture].particle_volume) {
                // The record bounds were checked above. Z is in the first matrix's column 0.
                const auto base = frame.particles[0] - max_bones + 2 * run.first;
                for (std::uint32_t i = 0; i < run.count; ++i) {
                    if (!std::isfinite(frame.units[base + 2 * i][3]))
                        fail("Non-finite particle volume coordinate");
                }
            }
            first += run.count;
        }
        if (first != quads) fail("Incomplete particle ranges");
        if (frame.weather_count > frame.weather.size()) fail("Invalid weather draw count");
        for (unsigned i = 0; i < frame.weather_count; ++i) {
            const auto& run = frame.weather[i];
            if (run.texture >= particle_draws.size() || particle_draws[run.texture].particle_volume ||
                run.kind > mission::WeatherKind::fog || !run.count || run.count > max_weather_instances ||
                run.base < max_bones || run.base - max_bones + 2ull * run.count > frame.units.size() ||
                run.cull > EffectCull::counter_clockwise || run.clamp > 15 || run.blend >= ParticleBlend::unsupported ||
                !mesh_pipelines[0][static_cast<std::size_t>(run.blend)])
                fail("Invalid weather draw range");
        }
        for (const auto runs : {frame.marks_drawn, frame.extras_drawn})
            for (const auto& run : runs) {
                const auto quads = std::uint64_t{run.first} + run.count;
                const auto side = static_cast<std::uint32_t>(std::clamp(run.push.values[0][0], 0.f, 1e3f));
                // Matrices that the quads read, by shape. A ribbon has one section more,
                // and a blade has three quads between two sections.
                const auto records = run.push.shape == ExtraShape::mark ? quads :
                                     run.push.shape == ExtraShape::ribbon ? (quads + 2) / 2 :
                                     run.push.shape == ExtraShape::blade || run.push.shape == ExtraShape::ripple ?
                                         (quads / 3 + 2) / 2 :
                                     run.push.shape == ExtraShape::sprite ? (quads + 3) / 4 :
                                     run.push.shape == ExtraShape::shaft ? (quads + 1) / 2 :
                                     sheet(run) ? (side * side + 3) / 4 : 0;
                if (!run.count || quads > (1u << 24) || run.blend >= extra_blends.size() ||
                    run.push.shape > (settled.view ? ExtraShape::liquid : ExtraShape::blade) ||
                    run.texture >= particle_draws.size() ||
                    (sheet(run) && (side < 2 || side > mission::Liquids::kSide || run.first ||
                                    run.count != (side - 1) * (side - 1) ||
                                    particle_draws[run.texture].particle_volume != (run.push.shape == ExtraShape::liquid))) ||
                    (records && (run.push.base < max_bones ||
                                 run.push.base - max_bones + records > frame.units.size())))
                    fail("Invalid mark or extra draw range");
            }
        if (frame.sparks_drawn.size() > mission::SparkClouds::kClouds) fail("Too many spark clouds");
        for (const auto& run : frame.sparks_drawn)
            if (run.base < max_bones || run.base - max_bones + 2ull + spark_joints > frame.units.size())
                fail("Invalid spark cloud");
        if (frame.flare && (frame.flare < max_bones || frame.flare - max_bones + 6ull > frame.units.size()))
            fail("Invalid lens flare records");
        const auto strips = frame.meta[2];
        if (strips && (!trail_draw.material || strips > trail_draw.instance_count ||
            strips > max_strips || frame.meta[1] < max_bones ||
            frame.meta[1] - max_bones + 2ull * strips > frame.units.size()))
            fail("Invalid sword trail draw range");
        if (frame.units.size() != frame.meta[0] || frame.units.size() > unit_capacity ||
            (!instance_capacity && !frame.units.empty() && frame.units.size() != unit_capacity)) {
            fail("the frame has " + std::to_string(frame.units.size()) + " unit matrices but the scene reserved " +
                 std::to_string(unit_capacity));
        }
        if (frame.placements.size() > instance_capacity || frame.ranges.size() != crowd_count) {
            fail("the frame has an invalid placement count or crowd table size");
        }
        for (const InstanceRange& range : frame.ranges) {
            if (range.first > frame.placements.size() || range.count > frame.placements.size() - range.first ||
                range.shadowless > range.count) {
                fail("a frame crowd exceeds the uploaded placements");
            }
        }
    }

    void select_water(FrameSlot& slot, const Frame& frame) const {
        slot.visible_water.clear();
        const auto volume = clip_volume(frame.camera);
        float nearest = std::numeric_limits<float>::max();
        for (std::size_t i = 0; i < water.size(); ++i) {
            const auto& surface = water[i];
            if (volume && clipped_planes(surface.bounds, *volume, clip_planes) == outside_clip) continue;
            // One reflection per camera. The guest measures the XZ distance
            // to the closest corner even if the eye is inside the rectangle.
            // A tie keeps the first visible region in registration order.
            const auto distance = [&](unsigned axis) {
                const float eye = frame.eye_time[axis];
                return std::min(std::abs(surface.bounds.min[axis] - eye),
                                std::abs(surface.bounds.max[axis] - eye));
            };
            const float x = distance(0), z = distance(2);
            const float squared = std::fma(z, z, x * x);
            if (squared < nearest) {
                nearest = squared;
                slot.water_height = surface.height;
            }
            slot.visible_water.push_back(i);
        }
    }

    void write_frame(FrameSlot& slot, const Frame& frame) {
        slot.strips = frame.meta[2];
        slot.weapon = frame.meta[3];
        slot.draw_player = frame.draw_player;
        auto* const bytes = static_cast<std::byte*>(slot.frame_data.mapped);
        std::memcpy(bytes, static_cast<const FrameData*>(&frame), sizeof(FrameData));
        if (!water.empty()) {
            select_water(slot, frame);
            if (!slot.visible_water.empty()) {
                auto fog_depth = frame.fog_depth;
                fog_depth[3] = slot.water_height;
                std::memcpy(bytes + offsetof(FrameData, fog_depth), fog_depth.data(), sizeof(fog_depth));
            }
        }
        if (!frame.units.empty()) {
            std::memcpy(bytes + sizeof(FrameData), frame.units.data(), frame.units.size_bytes());
        }
        if (!frame.placements.empty()) {
            std::memcpy(bytes + storage_bytes(), frame.placements.data(), frame.placements.size_bytes());
        }
    }

    // This prototype has no fallback: without 4x the cutouts would silently look different.
    bool supports_scene_samples(VkFormat format, VkImageUsageFlags usage) {
        VkImageFormatProperties properties{};
        const VkResult result = vkGetPhysicalDeviceImageFormatProperties(
            physical, format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, 0, &properties);
        if (result != VK_ERROR_FORMAT_NOT_SUPPORTED) check(result, "vkGetPhysicalDeviceImageFormatProperties");
        return properties.sampleCounts & scene_samples;
    }

    void require_scene_samples(VkFormat format, VkImageUsageFlags usage, const char* name) {
        if (!supports_scene_samples(format, usage)) {
            fail(std::string(name) + " targets do not support 4x MSAA, which this prototype requires, on " +
                 description);
        }
    }

    void create_targets(bool has_water, bool has_refraction) {
        if (std::max({width, height, shadow_size}) > max_image_size) fail("the render size is unsupported");
        VkFormatProperties properties;
        vkGetPhysicalDeviceFormatProperties(physical, depth_format, &properties);
        constexpr VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                                VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                                VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        if ((properties.optimalTilingFeatures & needed) != needed) fail("D32 linear shadow filtering is unsupported");

        require_scene_samples(color_format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, "R8G8B8A8_UNORM color");
        require_scene_samples(depth_format, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, "D32_SFLOAT depth");

        create_target(multisampled, color_format, {width, height}, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT, scene_samples);
        VkImageUsageFlags depth_usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        depth_sampled = supports_scene_samples(depth_format, depth_usage | VK_IMAGE_USAGE_SAMPLED_BIT);
        if (depth_sampled) depth_usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        create_target(depth, depth_format, {width, height}, depth_usage, VK_IMAGE_ASPECT_DEPTH_BIT, scene_samples);
        const VkExtent2D extent{width, height};
        const VkExtent2D history_extent = has_history_materials ? extent : VkExtent2D{1, 1};
        VkImageUsageFlags history_usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        if (has_history_materials) history_usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;

        vkGetPhysicalDeviceFormatProperties(physical, color_format, &properties);
        if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
            fail("screen history requires linear RGBA8 filtering");
        const auto require_target = [&](VkExtent2D size, VkImageUsageFlags usage) {
            VkImageFormatProperties support{};
            check(vkGetPhysicalDeviceImageFormatProperties(physical, color_format, VK_IMAGE_TYPE_2D,
                                                          VK_IMAGE_TILING_OPTIMAL, usage, 0, &support),
                  "vkGetPhysicalDeviceImageFormatProperties for resolved color or history");
            if (size.width > support.maxExtent.width || size.height > support.maxExtent.height ||
                !(support.sampleCounts & VK_SAMPLE_COUNT_1_BIT))
                fail("the resolved color or history extent exceeds the format limits");
        };
        require_target(extent, resolved_usage);
        require_target(history_extent, history_usage);
        create_target(color, color_format, extent, resolved_usage, VK_IMAGE_ASPECT_COLOR_BIT);
        create_target(history_image, color_format, history_extent, history_usage, VK_IMAGE_ASPECT_COLOR_BIT);
        if (has_water || has_refraction)
            create_target(backdrop, color_format, {width, height},
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT);
        if (has_water) {
            create_target(reflection, color_format, reflection_extent,
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT);
            create_target(reflection_depth, depth_format, reflection_extent,
                          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
        }
        create_target(shadow, depth_format, {shadow_size, shadow_size},
                      VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                      VK_IMAGE_ASPECT_DEPTH_BIT);
    }

    void create_samplers(bool has_water, bool has_refraction, bool particles, bool meshes) {
        auto info = make<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
        info.magFilter = info.minFilter = VK_FILTER_LINEAR;
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        info.addressModeU = info.addressModeV = info.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        info.anisotropyEnable = anisotropy > 1.0f;
        info.maxAnisotropy = std::max(anisotropy, 1.0f);
        info.maxLod = VK_LOD_CLAMP_NONE;
        check(vkCreateSampler(device, &info, nullptr, &texture_sampler), "vkCreateSampler");

        info.anisotropyEnable = VK_FALSE;
        info.maxAnisotropy = 1.0f;
        if (meshes) {
            for (unsigned i = 0; i < mesh_samplers.size(); ++i) {
                const auto edges = i < 4 ? i : i == 4 ? 0u : 3u;
                const auto address = [edges](unsigned bit) {
                    return edges & bit ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
                };
                auto mesh = info;
                mesh.addressModeU = address(1);
                mesh.addressModeV = address(2);
                mesh.anisotropyEnable = i >= 4 && anisotropy > 1.0f;
                mesh.maxAnisotropy = mesh.anisotropyEnable ? anisotropy : 1.0f;
                check(vkCreateSampler(device, &mesh, nullptr, &mesh_samplers[i]), "vkCreateSampler");
            }
        }
        info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.maxLod = 0.0f;
        if (particles)
            check(vkCreateSampler(device, &info, nullptr, &particle_sampler), "vkCreateSampler");
        if (has_water) {
            info.addressModeU = info.addressModeV = info.addressModeW = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            check(vkCreateSampler(device, &info, nullptr, &wave_sampler), "vkCreateSampler");
        }
        info.addressModeU = info.addressModeV = info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        check(vkCreateSampler(device, &info, nullptr, &history_sampler), "vkCreateSampler");
        if (has_refraction)
            check(vkCreateSampler(device, &info, nullptr, &backdrop_sampler), "vkCreateSampler");
        info.addressModeU = info.addressModeV = info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;  // Outside the map is lit.
        info.compareEnable = VK_TRUE;
        info.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        check(vkCreateSampler(device, &info, nullptr, &shadow_sampler), "vkCreateSampler");
    }

    // Textures share large blocks: one allocation each could exceed the driver limit.
    void create_textures(const std::vector<Image>& images, std::span<const std::uint32_t> mapped_cubes) {
        constexpr VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
        constexpr VkImageUsageFlags upload_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VkImageFormatProperties volume_limits{};
        if (std::ranges::any_of(images, &Image::volume)) {
            check(vkGetPhysicalDeviceImageFormatProperties(physical, format, VK_IMAGE_TYPE_3D,
                                                           VK_IMAGE_TILING_OPTIMAL, upload_usage, 0, &volume_limits),
                  "vkGetPhysicalDeviceImageFormatProperties for volume texture");
            VkFormatProperties properties{};
            vkGetPhysicalDeviceFormatProperties(physical, format, &properties);
            if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
                fail("volume textures require linear filtering");
        }
        textures.reserve(images.size());
        VkDeviceSize used = 0, capacity = 0;
        std::uint32_t block_type = 0;
        for (const Image& source : images) {
            const std::uint32_t largest = std::max(source.width, source.height);
            if (source.volume) {
                const auto& extent = volume_limits.maxExtent;
                if (source.width > extent.width || source.height > extent.height || source.depth > extent.depth ||
                    source.rgba.size() > volume_limits.maxResourceSize)
                    fail("a volume texture is larger than the device allows");
            } else if (largest > max_image_size) {
                fail("a texture is larger than the device allows");
            }
            Texture& texture = textures.emplace_back();
            // The spheres' cube and the volumes carry only level zero. In 3D this includes one-slice
            // images. The cubes of the materials need the others: fine relief minifies them.
            const auto index = static_cast<std::uint32_t>(textures.size() - 1);
            texture.levels = !source.volume && (source.layers == 1 ||
                                                std::ranges::find(mapped_cubes, index) != mapped_cubes.end()) ?
                static_cast<std::uint32_t>(std::bit_width(largest)) : 1u;
            const VkImageUsageFlags usage = source.volume ? upload_usage : upload_usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            create_image(texture.image, format, {source.width, source.height}, texture.levels,
                         usage, VK_SAMPLE_COUNT_1_BIT, source.layers, source.depth, source.volume);
            VkMemoryRequirements requirements;
            vkGetImageMemoryRequirements(device, texture.image, &requirements);
            const std::uint32_t type =
                memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkDeviceSize offset = align_up(used, requirements.alignment);
            if (type != block_type || offset + requirements.size > capacity) {
                capacity = std::max(texture_block_size, requirements.size);
                auto& block = texture_blocks.emplace_back();
                block = allocate(capacity, type);
                block_type = type;
                offset = 0;
            }
            check(vkBindImageMemory(device, texture.image, texture_blocks.back(), offset), "vkBindImageMemory");
            used = offset + requirements.size;
            create_view(texture.view, texture.image, format, VK_IMAGE_ASPECT_COLOR_BIT,
                        source.layers, source.volume);
        }
    }

    // Geometry and every texture travel in one staging buffer and one submission.
    void upload(const Scene& scene, const BorrowedDevice* lender) {
        index_offset = align_up(byte_size(scene.vertices), 16);
        instance_offset = align_up(index_offset + byte_size(scene.indices), 16);
        const VkDeviceSize geometry_size = instance_offset + byte_size(scene.instances);
        VkDeviceSize total = geometry_size;
        for (const Image& image : scene.images) total = align_up(total, 16) + byte_size(image.rgba);
        if (total > max_buffer_size || total > std::numeric_limits<std::size_t>::max())
            fail("the scene upload exceeds device or host buffer limits");

        create_buffer(geometry, geometry_size,
                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                          VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        create_buffer(staging, total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        auto* const bytes = static_cast<std::byte*>(staging.mapped);
        std::memcpy(bytes, scene.vertices.data(), byte_size(scene.vertices));
        std::memcpy(bytes + index_offset, scene.indices.data(), byte_size(scene.indices));
        std::memcpy(bytes + instance_offset, scene.instances.data(), byte_size(scene.instances));

        FrameSlot& slot = slots[0];
        begin(slot);
        const VkBufferCopy geometry_copy{0, 0, geometry_size};
        vkCmdCopyBuffer(slot.commands, staging.handle, geometry.handle, 1, &geometry_copy);
        auto geometry_ready = make<VkMemoryBarrier2>(VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
        geometry_ready.srcStageMask = transfer_stage;
        geometry_ready.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        geometry_ready.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT;
        geometry_ready.dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT;
        memory_barrier(slot.commands, geometry_ready);

        VkDeviceSize offset = geometry_size;
        for (std::size_t i = 0; i < scene.images.size(); ++i) {
            const Image& image = scene.images[i];
            offset = align_up(offset, 16);
            std::memcpy(bytes + offset, image.rgba.data(), image.rgba.size());
            upload_texture(slot.commands, textures[i], image, offset);
            offset += image.rgba.size();
        }
        // Keep bindings 3 and 4 valid even before the first copy or in scenes with no readers.
        // No run samples these images until their contents have been written.
        for (const auto image : {history_image.image, settled.image})
            if (image) transition(slot.commands, {image_barrier(image, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_NONE,
                VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT)});
        check(vkEndCommandBuffer(slot.commands), "vkEndCommandBuffer");
        submit(slot, VK_NULL_HANDLE, VK_NULL_HANDLE, lender);
        wait_upload(slot);
        destroy(staging);
    }

    void upload_texture(VkCommandBuffer commands, const Texture& texture, const Image& source,
                        VkDeviceSize offset) {
        const auto level_barrier = [&](VkImageLayout from, VkImageLayout to, VkAccessFlags2 src_access,
                                       VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access,
                                       std::uint32_t first, std::uint32_t count) {
            transition(commands, {image_barrier(texture.image, VK_IMAGE_ASPECT_COLOR_BIT, from, to, transfer_stage,
                                                src_access, dst_stage, dst_access, first, count)});
        };
        level_barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_2_NONE,
                      transfer_stage, VK_ACCESS_2_TRANSFER_WRITE_BIT, 0, texture.levels);

        VkBufferImageCopy copy{};
        copy.bufferOffset = offset;
        // A volume has one array layer. Its packed slices are the copy extent's Z.
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, source.layers};
        copy.imageExtent = {source.width, source.height, source.depth};
        vkCmdCopyBufferToImage(commands, staging.handle, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                               &copy);

        std::uint32_t level_width = source.width, level_height = source.height;
        for (std::uint32_t level = 1; level < texture.levels; ++level) {
            level_barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          VK_ACCESS_2_TRANSFER_WRITE_BIT, transfer_stage, VK_ACCESS_2_TRANSFER_READ_BIT, level - 1, 1);
            const std::uint32_t next_width = std::max(level_width / 2, 1u);
            const std::uint32_t next_height = std::max(level_height / 2, 1u);
            VkImageBlit blit = whole_blit(level - 1, corner(level_width, level_height), level,
                                          corner(next_width, next_height));
            blit.srcSubresource.layerCount = blit.dstSubresource.layerCount = source.layers;
            vkCmdBlitImage(commands, texture.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, texture.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
            level_width = next_width;
            level_height = next_height;
        }

        if (texture.levels > 1) {
            level_barrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_ACCESS_2_NONE,
                          texture_stages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 0, texture.levels - 1);
        }
        level_barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
                      VK_ACCESS_2_TRANSFER_WRITE_BIT, texture_stages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                      texture.levels - 1, 1);
    }

    void create_descriptors(const Scene& scene) {
        std::array<VkDescriptorSetLayoutBinding, 5> frame_bindings{};
        frame_bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        frame_bindings[0].descriptorCount = 1;
        frame_bindings[0].stageFlags = both_stages;
        frame_bindings[1].binding = 1;
        frame_bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        frame_bindings[1].descriptorCount = 1;
        frame_bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        frame_bindings[2] = frame_bindings[1];
        frame_bindings[2].binding = 2;
        frame_bindings[2].descriptorCount = 2;  // CUBEMAP and CUBEMAP1.
        frame_bindings[3] = frame_bindings[1];
        frame_bindings[3].binding = 3;
        frame_bindings[3].descriptorCount = 2;
        frame_bindings[4] = frame_bindings[1];
        frame_bindings[4].binding = 4;
        auto layout = make<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        layout.bindingCount = static_cast<std::uint32_t>(frame_bindings.size());
        layout.pBindings = frame_bindings.data();
        check(vkCreateDescriptorSetLayout(device, &layout, nullptr, &frame_layout), "vkCreateDescriptorSetLayout");

        // All refractive materials read the world resolve at 1. Ocean uses
        // binding 2 for the planar reflection; Ryvius uses 2 and 3 for 3D fields.
        std::array<VkDescriptorSetLayoutBinding, 4> material_bindings{};
        auto& material_binding = material_bindings[0];
        material_binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        material_binding.descriptorCount = material_slots;
        material_binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        for (std::uint32_t i = 1; i < material_bindings.size(); ++i) {
            material_bindings[i] = frame_bindings[1];
            material_bindings[i].binding = i;
        }
        layout.bindingCount = backdrop_sampler ? 4 : reflection.view ? 3 : 1;
        layout.pBindings = material_bindings.data();
        check(vkCreateDescriptorSetLayout(device, &layout, nullptr, &material_layout), "vkCreateDescriptorSetLayout");

        // Share a descriptor set only when the images and sampler state agree.
        const auto material_key = [](const Batch& b) {
            const bool distinct = b.kind == Kind::water || b.kind == Kind::particle || b.kind == Kind::effect;
            return std::pair{b.textures, distinct ? b.kind : Kind::prop};
        };
        std::map<decltype(material_key(Batch{})), VkDescriptorSet> materials;
        for (const Batch& batch : scene.batches) {
            if (batch.index_count && batch.instance_count) materials.try_emplace(material_key(batch));
        }

        const auto slot_count = static_cast<std::uint32_t>(slots.size());
        const bool shafts = scene.profile.key && scene.particle_pack;
        const auto set_count = std::uint64_t{slot_count} + materials.size() + shafts;
        const auto sampler_count = 6ull * slot_count +
            std::uint64_t{materials.size() + shafts} * (material_slots + layout.bindingCount - 1u);
        if (set_count > UINT32_MAX || sampler_count > UINT32_MAX)
            fail("the scene descriptor pool exceeds Vulkan counts");
        const std::array<VkDescriptorPoolSize, 2> sizes{{
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, slot_count},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, static_cast<std::uint32_t>(sampler_count)},
        }};
        auto pool = make<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        pool.maxSets = static_cast<std::uint32_t>(set_count);
        pool.poolSizeCount = static_cast<std::uint32_t>(sizes.size());
        pool.pPoolSizes = sizes.data();
        check(vkCreateDescriptorPool(device, &pool, nullptr, &descriptor_pool), "vkCreateDescriptorPool");

        for (FrameSlot& slot : slots) {
            slot.set = allocate_set(frame_layout, descriptor_pool);
            const VkDescriptorBufferInfo frame_data{slot.frame_data.handle, 0, storage_bytes()};
            const VkDescriptorImageInfo shadow_map{shadow_sampler, shadow.view, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL};
            const auto& cubes = scene.environment_cubes;
            const VkDescriptorImageInfo environment[] = {
                {texture_sampler, textures[cubes[0]].view, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL},
                {texture_sampler, textures[cubes[1]].view, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL}};
            // Share the image, including its copy and barriers. The regular
            // particle sampler uses linear repeat with LOD fixed to zero.
            const VkDescriptorImageInfo history[] = {
                {history_sampler, history_image.view, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL},
                {particle_sampler ? particle_sampler : history_sampler, history_image.view,
                 VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL}};
            const VkDescriptorImageInfo before_effects{history_sampler, settled.view ? settled.view : history_image.view,
                                                       VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL};
            std::array<VkWriteDescriptorSet, 5> writes;
            writes.fill(make<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET));
            writes[0].dstSet = writes[1].dstSet = slot.set;
            writes[0].descriptorCount = writes[1].descriptorCount = 1;
            writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            writes[0].pBufferInfo = &frame_data;
            writes[1].dstBinding = 1;
            writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[1].pImageInfo = &shadow_map;
            writes[2] = writes[1];
            writes[2].dstBinding = 2;
            writes[2].descriptorCount = frame_bindings[2].descriptorCount;
            writes[2].pImageInfo = environment;
            writes[3] = writes[1];
            writes[3].dstBinding = 3;
            writes[3].descriptorCount = frame_bindings[3].descriptorCount;
            writes[3].pImageInfo = history;
            writes[4] = writes[1];
            writes[4].dstBinding = 4;
            writes[4].pImageInfo = &before_effects;
            vkUpdateDescriptorSets(device, static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
        }
        for (auto& [key, set] : materials) {
            const auto& [indices, group] = key;
            const bool ocean = group == Kind::water;
            set = allocate_set(material_layout, descriptor_pool);
            const bool cube = scene.images[indices[0]].layers == 6;
            const bool volumes = cube && scene.images[indices[1]].volume;
            std::array<VkDescriptorImageInfo, material_slots> infos;
            for (std::size_t i = 0; i < infos.size(); ++i) {
                const auto index = indices[cube ? 0 : i];
                const auto sampler = group == Kind::particle ? particle_sampler :
                                     group == Kind::effect ? mesh_samplers[std::min(i, mesh_samplers.size() - 1)] :
                                     ocean && i == 1 ? wave_sampler : texture_sampler;
                infos[i] = {sampler, textures[index].view, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL};
            }
            auto write = make<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
            write.dstSet = set;
            write.descriptorCount = material_slots;
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = infos.data();
            vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
            const auto bind = [&](std::uint32_t binding, VkSampler sampler, VkImageView view) {
                const VkDescriptorImageInfo map{sampler, view, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL};
                write.dstBinding = binding;
                write.descriptorCount = 1;
                write.pImageInfo = &map;
                vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
            };
            if (ocean) {
                bind(1, wave_sampler, backdrop.view);
                bind(2, wave_sampler, reflection.view);
            } else if (cube) {
                bind(1, backdrop_sampler, backdrop.view);
                if (volumes) {
                    bind(2, texture_sampler, textures[indices[1]].view);
                    bind(3, texture_sampler, textures[indices[2]].view);
                }
            }
        }

        if (shafts) {
            // A missing one is never drawn, but every slot needs a 2D view.
            std::array<VkDescriptorImageInfo, material_slots> infos;
            const auto any = pack_images(scene).front();
            infos.fill({particle_sampler, textures[any].view, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL});
            for (std::size_t i = 0; i < shaft_textures.size(); ++i)
                if (const auto image = flat_image(scene, shaft_textures[i])) infos[i].imageView = textures[*image].view;
            shaft_set = allocate_set(material_layout, descriptor_pool);
            auto write = make<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
            write.dstSet = shaft_set;
            write.descriptorCount = material_slots;
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = infos.data();
            vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
        }

        draws.reserve(scene.batches.size());
        if (scene.particle_pack) particle_draws.reserve(scene.profile.particles.textures.size());
        mesh_draws.reserve(scene.profile.particles.meshes.size());
        for (const Batch& batch : scene.batches) {
            if (batch.index_count == 0 || batch.instance_count == 0) continue;
            DrawCall call{batch.kind, batch.first_index, batch.index_count, batch.first_instance,
                          batch.instance_count, 0, materials.at(material_key(batch)), batch.weapon, batch.crowd};
            call.translucent = batch.translucent;
            call.shadowless = batch.shadowless;
            call.opacity = batch.opacity;
            call.specular_power = batch.specular_power;
            call.finish = batch.finish;
            call.light = batch.material;
            call.normal_map = bumped(batch.finish) && batch.textures[2] != batch.textures[0] &&
                              batch.textures[2] != batch.textures[1];
            if (batch.kind == Kind::prop && (batch.crowd || batch.fade_crowd)) {
                if (const auto mesh = mesh_bounds(scene, call)) {
                    for (unsigned axis = 0; axis < 3; ++axis) {
                        call.box[0][axis] = .5f * (mesh->min[axis] + mesh->max[axis]);
                        // A little larger, for the rounding of both.
                        call.box[1][axis] = .5001f * (mesh->max[axis] - mesh->min[axis]) + .01f;
                    }
                    call.box[1][3] = 1.f;
                }
            }
            if (batch.kind == Kind::particle) {
                call.particle_volume = scene.images[batch.textures[0]].volume;
                particle_draws.push_back(call);
            } else if (batch.kind == Kind::effect) {
                mesh_draws.push_back(call);
            } else if (batch.kind == Kind::trail) {
                if (trail_draw.material || call.crowd || call.first_instance || call.index_count != 6)
                    fail("invalid sword trail table");
                trail_draw = call;
            } else if (batch.kind == Kind::water) {
                add_water(scene, call);
            } else if (batch.kind == Kind::orb) {
                for (const auto range : {batch.crowd, batch.fade_crowd}) {
                    if (!range) continue;
                    call.crowd = range;
                    call.fading = range != batch.crowd;
                    orb_draws.push_back(call);
                    auto caster = call;
                    caster.kind = Kind::actor;
                    caster.fading = caster.translucent = false;
                    caster.shadow_only = true;
                    draws.push_back(caster);
                }
            } else if (refracts(batch.kind)) {
                auto& effect = batch.kind == Kind::waterglass ? glass_draw : ryvius_draw;
                if (effect.crowd) fail("duplicate refractive batch");
                effect = call;
            } else {
                draws.push_back(call);
                if (batch.fade_crowd) {
                    // Only the instance range changes. Each throw casts exactly
                    // one normal shadow, even during its last 79 steps. A prop
                    // or a fallen unit casts it if its range says so.
                    call.crowd = batch.fade_crowd;
                    call.fading = true;
                    draws.push_back(call);
                }
            }
        }
        first_translucent = draws.size();
        // Keep the authored order within each pass, with additive effects last.
        if (backdrop.view || std::ranges::any_of(draws, [](const auto& d) {
                return d.fading || d.translucent;
            })) {
            const auto priority = [](const DrawCall& d) {
                return d.fading ? 2 : d.translucent ? 1 : 0;
            };
            std::stable_sort(draws.begin(), draws.end(), [&](const DrawCall& a, const DrawCall& b) {
                return priority(a) < priority(b);
            });
            const auto first = std::ranges::find_if(draws, [&](const DrawCall& d) { return priority(d) != 0; });
            first_translucent = static_cast<std::size_t>(first - draws.begin());
        }
    }

    // Scene images of the particle pack, in its order. The first is always 2D.
    static std::vector<std::uint32_t> pack_images(const Scene& scene) {
        std::vector<std::uint32_t> images;
        for (const Batch& batch : scene.batches)
            if (batch.kind == Kind::particle) images.push_back(batch.textures[0]);
        return images;
    }

    static std::optional<std::uint32_t> flat_image(const Scene& scene, std::string_view name) {
        const auto index = particle_texture(scene, name);
        if (!index) return std::nullopt;
        const auto image = pack_images(scene).at(*index);
        return scene.images[image].volume ? std::nullopt : std::optional(image);
    }

    void add_water(const Scene& scene, DrawCall call) {
        const auto mesh = mesh_bounds(scene, call);
        if (!mesh) fail("invalid water surface bounds");
        // Use the authored base plane independently of conservative cull padding.
        const auto& point = scene.vertices[scene.indices[call.first_index]].position;
        const auto models = std::span(scene.instances).subspan(call.first_instance, call.instance_count);
        call.instance_count = 1;
        for (const auto& model : models) {
            auto bounds = instance_bounds(*mesh, model);
            if (!bounds) fail("invalid water surface placement");
            const float height = model[1]*point[0] + model[5]*point[1] + model[9]*point[2] + model[13];
            bounds->max[1] = std::nextafter(bounds->max[1] + water_crest, infinite_bound);
            water.push_back({call, *bounds, height});
            ++call.first_instance;
        }
    }

    void create_culling(const Scene& scene) {
        if (!scene.profile.key || draws.size() > std::numeric_limits<std::uint32_t>::max()) return;
        const auto eligible = [](const DrawCall& call) {
            return !call.crowd && !call.translucent &&
                   (call.kind == Kind::prop || call.kind == Kind::terrain) &&
                   std::uint64_t{call.first_instance} + call.instance_count <=
                       std::numeric_limits<std::uint32_t>::max() &&
                   std::uint64_t{call.index_count / 3} * call.instance_count >= cull_batch_triangles;
        };
        std::uint64_t triangles = 0;
        for (const auto& call : draws) {
            if (eligible(call)) triangles += std::uint64_t{call.index_count / 3} * call.instance_count;
            if (triangles >= cull_scene_triangles) break;
        }
        if (triangles < cull_scene_triangles) return;

        for (std::size_t i = 0; i < draws.size(); ++i) {
            auto& call = draws[i];
            if (!eligible(call)) continue;
            const auto mesh = mesh_bounds(scene, call);
            if (!mesh) continue;
            const std::uint32_t mesh_triangles = call.index_count / 3;  // Nonzero for eligible draws.
            const auto instances_per_box = std::clamp((triangles_per_box + mesh_triangles - 1) / mesh_triangles,
                                                      1u, max_instances_per_box);
            CullBatch batch{.first_box = cull_boxes.size(), .instances_per_box = instances_per_box,
                            .draw_index = static_cast<std::uint32_t>(i)};
            const auto matrices = std::span(scene.instances).subspan(call.first_instance, call.instance_count);
            if (!add_cull_boxes(*mesh, matrices, batch)) {
                cull_boxes.resize(batch.first_box);
                continue;
            }
            cull_batches.push_back(batch);
            call.cull = static_cast<std::uint32_t>(cull_batches.size());
        }
        for (auto& slot : slots) slot.visible_static.resize(cull_batches.size());
    }

    static std::optional<Bounds> mesh_bounds(const Scene& scene, const DrawCall& call) {
        Bounds bounds;
        for (const auto i : std::span(scene.indices).subspan(call.first_index, call.index_count)) {
            const auto& p = scene.vertices[i].position;
            if (!std::ranges::all_of(p, safe_cull_input)) return std::nullopt;
            for (unsigned axis = 0; axis < 3; ++axis) {
                bounds.min[axis] = std::min(bounds.min[axis], p[axis]);
                bounds.max[axis] = std::max(bounds.max[axis], p[axis]);
            }
        }
        return bounds;
    }

    bool add_cull_boxes(const Bounds& mesh, std::span<const Mat4> matrices, CullBatch& batch) {
        const bool split = matrices.size() > batch.instances_per_box;
        while (!matrices.empty()) {
            const auto count = std::min(matrices.size(), std::size_t{batch.instances_per_box});
            Bounds box;
            for (const Mat4& model : matrices.first(count)) {
                const auto bounds = instance_bounds(mesh, model);
                if (!bounds) return false;
                box.include(*bounds);
            }
            batch.bounds.include(box);
            if (split) cull_boxes.push_back(box);
            matrices = matrices.subspan(count);
        }
        batch.box_count = cull_boxes.size() - batch.first_box;
        return true;
    }

    VkDescriptorSet allocate_set(VkDescriptorSetLayout layout, VkDescriptorPool pool) {
        auto info = make<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
        info.descriptorPool = pool;
        info.descriptorSetCount = 1;
        info.pSetLayouts = &layout;
        VkDescriptorSet set{};
        check(vkAllocateDescriptorSets(device, &info, &set), "vkAllocateDescriptorSets");
        return set;
    }

    // --- Pipelines ------------------------------------------------------------

    VkShaderModule load_shader(const std::filesystem::path& path) {
        const std::vector<std::uint32_t> words = read_spirv(path);
        auto info = make<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        info.codeSize = byte_size(words);
        info.pCode = words.data();
        shaders.emplace_back(VK_NULL_HANDLE);
        VkShaderModule module{};
        const auto result = vkCreateShaderModule(device, &info, nullptr, &module);
        if (result != VK_SUCCESS) throw VulkanError(result, "vkCreateShaderModule");
        shaders.back() = module;
        return module;
    }

    void create_pipelines(const std::filesystem::path& directory, bool weather) {
        const std::array set_layouts{frame_layout, material_layout};
        const VkPushConstantRange kind_range{both_stages, 0, sizeof(MaterialPush)};
        auto layout = make<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        layout.setLayoutCount = static_cast<std::uint32_t>(set_layouts.size());
        layout.pSetLayouts = set_layouts.data();
        layout.pushConstantRangeCount = 1;
        layout.pPushConstantRanges = &kind_range;
        check(vkCreatePipelineLayout(device, &layout, nullptr, &pipeline_layout), "vkCreatePipelineLayout");

        const VkShaderModule shadow_vertex = load_shader(directory / "shadow.vert.spv");
        const VkShaderModule shadow_fragment = load_shader(directory / "shadow.frag.spv");
        const VkShaderModule scene_vertex = load_shader(directory / "scene.vert.spv");
        const VkShaderModule scene_fragment = load_shader(directory / "scene.frag.spv");
        create_pipeline(shadow_pipeline, shadow_vertex, shadow_fragment, Pass::shadow);
        create_pipeline(alpha_pipeline, scene_vertex, scene_fragment, Pass::alpha);
        create_pipeline(opaque_pipeline, scene_vertex, scene_fragment, Pass::opaque);
        if (!water.empty()) {
            create_pipeline(ocean_pipeline, scene_vertex, load_shader(directory / "ocean.frag.spv"), Pass::ocean);
            create_pipeline(reflection_pipeline, scene_vertex, scene_fragment, Pass::reflection);
        }
        const bool planar = std::ranges::any_of(particle_draws, [](const DrawCall& draw) {
            return !draw.particle_volume;
        });
        if (trail_draw.material || planar)
            create_pipeline(trail_pipeline, scene_vertex, scene_fragment, Pass::trail);
        if (planar)
            create_pipeline(add_pipeline, scene_vertex, scene_fragment, Pass::add);
        if (!mesh_draws.empty() || weather) {
            for (const auto depth : {EffectDepth::disabled, EffectDepth::enabled}) {
                auto& variants = mesh_pipelines[static_cast<std::size_t>(depth)];
                for (std::size_t i = 0; i < effect_passes.size(); ++i) {
                    const auto pass = effect_passes[i];
                    create_pipeline(variants[i], scene_vertex, scene_fragment, pass, depth);
                }
                for (const auto op : effect_reversed)
                    create_pipeline(variants[static_cast<std::size_t>(op)], scene_vertex, scene_fragment,
                                    Pass::alpha, depth, op);
                if (!mesh_draws.empty())
                    create_pipeline(solid_pipelines[static_cast<std::size_t>(depth)], scene_vertex, scene_fragment,
                                    Pass::solid, depth);
            }
        }
        const auto extended = [&](bool volume, VkShaderModule fragment) {
            auto& table = particle_variants[volume];
            for (unsigned i = 0; i < table.size(); ++i) {
                const auto op = static_cast<ParticleBlend>(mission::kFirstExtendedBlend + i);
                create_pipeline(table[i], scene_vertex, fragment, Pass::alpha, std::nullopt, op);
            }
        };
        if (planar) extended(false, scene_fragment);
        if (std::ranges::any_of(particle_draws, &DrawCall::particle_volume)) {
            const auto fragment = load_shader(directory / "volume.frag.spv");
            create_pipeline(volume_alpha_pipeline, scene_vertex, fragment, Pass::alpha);
            create_pipeline(volume_additive_pipeline, scene_vertex, fragment, Pass::trail);
            create_pipeline(volume_add_pipeline, scene_vertex, fragment, Pass::add);
            extended(true, fragment);
        }
        if (glass_draw.crowd)
            create_pipeline(glass_pipeline, load_shader(directory / "glass.vert.spv"),
                            load_shader(directory / "glass.frag.spv"), Pass::waterglass);
        if (ryvius_draw.crowd)
            create_pipeline(ryvius_pipeline, load_shader(directory / "ryvius.vert.spv"),
                            load_shader(directory / "ryvius.frag.spv"), Pass::ryvius);
        if (orb_draws.empty()) return;
        try {
            const auto vertex = load_shader(directory / "orb.vert.spv"), fragment = load_shader(directory / "orb.frag.spv");
            create_pipeline(orb_pipelines[0], vertex, fragment, Pass::orb);
            create_pipeline(orb_pipelines[1], vertex, fragment, Pass::orb_layer);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "Orbs of the epilogue unavailable: %s\n", error.what());
        }
    }

    void create_pipeline(VkPipeline& pipeline, VkShaderModule vertex, VkShaderModule fragment, Pass pass,
                         std::optional<EffectDepth> effect_depth = std::nullopt,
                         ParticleBlend extended = ParticleBlend::unsupported) {
        const bool is_shadow = pass == Pass::shadow;
        const bool is_reflection = pass == Pass::reflection;

        std::array<VkPipelineShaderStageCreateInfo, 2> stages;
        stages.fill(make<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO));
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vertex;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fragment;
        stages[0].pName = stages[1].pName = "main";
        const VkBool32 enabled = VK_TRUE;
        const bool scale_for_max = extended == ParticleBlend::max_scaled;
        const VkSpecializationMapEntry entry{scale_for_max ? 1u : 0u, 0, sizeof(enabled)};
        const VkSpecializationInfo specialization{1, &entry, sizeof(enabled), &enabled};
        if (is_reflection) stages[0].pSpecializationInfo = &specialization;
        if (is_reflection || scale_for_max) stages[1].pSpecializationInfo = &specialization;

        const std::array<VkVertexInputBindingDescription, 2> bindings{{
            {0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX},
            {1, sizeof(Mat4), VK_VERTEX_INPUT_RATE_INSTANCE},
        }};
        const std::array<VkVertexInputAttributeDescription, 11> attributes{{
            {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, position)},
            {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, normal)},
            {2, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, uv)},
            {3, 0, VK_FORMAT_R32_UINT, offsetof(Vertex, diffuse)},
            {4, 0, VK_FORMAT_R32_UINT, offsetof(Vertex, emissive)},
            {5, 0, VK_FORMAT_R16G16B16A16_UINT, offsetof(Vertex, joints)},
            {6, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vertex, weights)},
            {7, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
            {8, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 16},
            {9, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 32},
            {10, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 48},
        }};
        auto input = make<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        input.vertexBindingDescriptionCount = static_cast<std::uint32_t>(bindings.size());
        input.pVertexBindingDescriptions = bindings.data();
        input.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(attributes.size());
        input.pVertexAttributeDescriptions = attributes.data();
        auto assembly = make<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        const VkExtent2D extent = is_shadow ? VkExtent2D{shadow_size, shadow_size} :
                                  is_reflection ? reflection_extent : VkExtent2D{width, height};
        const VkViewport viewport{0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height),
                                  0.0f, 1.0f};
        const VkRect2D scissor{{0, 0}, extent};
        auto view = make<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
        view.viewportCount = 1;
        view.pViewports = &viewport;
        view.scissorCount = 1;
        view.pScissors = &scissor;

        auto raster = make<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        // The closed WaterBomb mesh winds clockwise after the projection's Y flip.
        raster.cullMode = (pass == Pass::waterglass || pass == Pass::ryvius || pass == Pass::orb || pass == Pass::orb_layer) ?
            VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
        // The mirror reverses orientation. Keep the material's shell side.
        raster.frontFace = is_reflection ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        raster.lineWidth = 1.0f;
        raster.depthBiasEnable = is_shadow;
        raster.depthBiasConstantFactor = is_shadow ? shadow_bias_constant : 0.0f;
        raster.depthBiasSlopeFactor = is_shadow ? shadow_bias_slope : 0.0f;
        auto samples = make<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
        samples.rasterizationSamples = is_shadow || is_reflection ? VK_SAMPLE_COUNT_1_BIT : scene_samples;
        samples.alphaToCoverageEnable = pass == Pass::opaque;
        auto depth_state = make<VkPipelineDepthStencilStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
        depth_state.depthTestEnable = effect_depth != EffectDepth::disabled;
        depth_state.depthWriteEnable = pass == Pass::opaque || pass == Pass::solid || pass == Pass::orb || is_shadow || is_reflection;
        depth_state.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

        VkPipelineColorBlendAttachmentState attachment{};
        const bool add = pass == Pass::add || pass == Pass::trail;
        attachment.blendEnable = add || pass == Pass::alpha || pass == Pass::ocean || pass == Pass::ryvius ||
                                 pass == Pass::orb_layer;
        attachment.srcColorBlendFactor = pass == Pass::add ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_SRC_ALPHA;
        attachment.dstColorBlendFactor = add ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        attachment.colorBlendOp = VK_BLEND_OP_ADD;
        // The captured rigid mesh profiles use the same factors for RGB and alpha.
        // Keep the alpha behavior of the existing shared pipelines for other draws.
        attachment.srcAlphaBlendFactor = effect_depth ? attachment.srcColorBlendFactor : VK_BLEND_FACTOR_ONE;
        attachment.dstAlphaBlendFactor = effect_depth ? attachment.dstColorBlendFactor :
            pass == Pass::add ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        attachment.alphaBlendOp = VK_BLEND_OP_ADD;
        if (extended != ParticleBlend::unsupported) {
            // All extended profiles require symmetric RGB and alpha at submission.
            const auto src = (scale_for_max || extended == ParticleBlend::reverse_one) ?
                VK_BLEND_FACTOR_ONE : extended == ParticleBlend::reverse_darken ?
                VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_SRC_ALPHA;
            const bool attenuate = extended == ParticleBlend::reverse_darken ||
                                   extended == ParticleBlend::reverse_attenuated;
            const auto dst = attenuate ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE;
            attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor = src;
            attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = dst;
            attachment.colorBlendOp = attachment.alphaBlendOp =
                scale_for_max ? VK_BLEND_OP_MAX : VK_BLEND_OP_REVERSE_SUBTRACT;
        }
        attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                    VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        auto blend = make<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
        blend.attachmentCount = is_shadow ? 0 : 1;
        blend.pAttachments = &attachment;

        auto rendering = make<VkPipelineRenderingCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
        rendering.colorAttachmentCount = is_shadow ? 0 : 1;
        rendering.pColorAttachmentFormats = &color_format;
        rendering.depthAttachmentFormat = depth_format;

        auto info = make<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
        info.pNext = &rendering;
        info.stageCount = static_cast<std::uint32_t>(stages.size());
        info.pStages = stages.data();
        info.pVertexInputState = &input;
        info.pInputAssemblyState = &assembly;
        info.pViewportState = &view;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &samples;
        info.pDepthStencilState = &depth_state;
        info.pColorBlendState = &blend;
        // Rigid draws can change winding within one material. Only these
        // pipelines use dynamic culling (core in the required Vulkan 1.3).
        const VkDynamicState cull = VK_DYNAMIC_STATE_CULL_MODE;
        auto dynamic = make<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
        dynamic.dynamicStateCount = 1;
        dynamic.pDynamicStates = &cull;
        if (effect_depth) info.pDynamicState = &dynamic;
        info.layout = pipeline_layout;
        check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline),
              "vkCreateGraphicsPipelines");
    }

    void create_extras(const std::filesystem::path& directory) {
        const VkShaderModule vertex = load_shader(directory / "extras.vert.spv");
        const std::array fragments{load_shader(directory / "extras.frag.spv"),
                                   load_shader(directory / "extras_volume.frag.spv")};
        const auto factor = [](std::uint8_t value) {
            switch (value) {
            case 0: return VK_BLEND_FACTOR_ZERO;
            case 1: return VK_BLEND_FACTOR_ONE;
            case 4: return VK_BLEND_FACTOR_SRC_COLOR;
            case 6: return VK_BLEND_FACTOR_SRC_ALPHA;
            case 7: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            }
            fail("Unknown factor in extra_blends");
        };
        const auto create = [&](VkPipeline& pipeline, unsigned volume, const mission::StripBlend& blend, bool solid) {
            VkPipelineColorBlendAttachmentState attachment{};
            attachment.blendEnable = VK_TRUE;
            attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor = factor(blend.source);
            attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = factor(blend.target);
            attachment.colorBlendOp = attachment.alphaBlendOp =
                blend.op == 4 ? VK_BLEND_OP_REVERSE_SUBTRACT : VK_BLEND_OP_ADD;
            create_quad_pipeline(pipeline, vertex, fragments[volume], {width, height}, attachment, pipeline_layout, solid);
        };
        for (unsigned volume = 0; volume < 2; ++volume)
            for (std::size_t i = 0; i < extra_blends.size(); ++i)
                create(extra_pipelines[volume][i], volume, extra_blends[i], false);
        create(stone_pipeline, 1, {0, 6, 7}, true);
    }

    void create_liquids(const std::filesystem::path& directory) {
        VkPipelineColorBlendAttachmentState attachment{};
        attachment.blendEnable = VK_TRUE;
        attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        const auto vertex = load_shader(directory / "liquid.vert.spv");
        for (unsigned i = 0; i < 2; ++i)
            create_quad_pipeline(liquid_pipelines[i], vertex, load_shader(directory / (i ? "liquid.frag.spv" : "water.frag.spv")),
                                 {width, height}, attachment, pipeline_layout, false);
    }

    static bool sheet(const ExtraRun& run) {
        return run.push.shape == ExtraShape::water || run.push.shape == ExtraShape::liquid;
    }

    // --- Clouds of the wind orbs ----------------------------------------------

    void destroy_clouds() {
        vkDestroyPipeline(device, std::exchange(cloud_compose_pipeline, {}), nullptr);
        for (auto& pipeline : cloud_pipelines) vkDestroyPipeline(device, std::exchange(pipeline, {}), nullptr);
        vkDestroyPipelineLayout(device, std::exchange(cloud_pipeline_layout, {}), nullptr);
        vkDestroyDescriptorPool(device, std::exchange(cloud_pool, {}), nullptr);
        vkDestroyDescriptorSetLayout(device, std::exchange(cloud_layout, {}), nullptr);
        destroy(cloud);
    }

    void create_clouds(const std::filesystem::path& directory, const Scene& scene) {
        const auto texture = particle_texture(scene, spark_texture);
        if (!scene.spark_points[1] || !texture) return;  // ExtraDraws has already said so.
        const auto image = pack_images(scene).at(*texture);
        if (!scene.images[image].volume) return;
        if (!depth_sampled) fail("4x MSAA depth cannot be sampled");
        cloud_points = scene.spark_points;
        const auto rows = std::min(height, cloud_rows);
        cloud_extent = {std::max(1u, static_cast<std::uint32_t>(std::uint64_t{width} * rows / height)), rows};
        create_target(cloud, color_format, cloud_extent,
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        const std::array images{clamped(depth.view),
                                VkDescriptorImageInfo{particle_sampler, textures[image].view, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL},
                                clamped(cloud.view)};
        std::array<VkDescriptorSetLayoutBinding, images.size()> bindings{};
        for (std::uint32_t i = 0; i < bindings.size(); ++i)
            bindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        auto layout = make<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        layout.bindingCount = static_cast<std::uint32_t>(bindings.size());
        layout.pBindings = bindings.data();
        check(vkCreateDescriptorSetLayout(device, &layout, nullptr, &cloud_layout), "vkCreateDescriptorSetLayout");
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, layout.bindingCount};
        auto pool = make<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        pool.maxSets = pool.poolSizeCount = 1;
        pool.pPoolSizes = &size;
        check(vkCreateDescriptorPool(device, &pool, nullptr, &cloud_pool), "vkCreateDescriptorPool");
        cloud_set = allocate_set(cloud_layout, cloud_pool);
        auto write = make<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        write.dstSet = cloud_set;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        for (const auto& info : images) {
            write.pImageInfo = &info;
            vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
            ++write.dstBinding;
        }

        // The first set and the constants are those of pipeline_layout, and stay bound.
        const std::array sets{frame_layout, cloud_layout};
        const VkPushConstantRange range{both_stages, 0, sizeof(ExtraPush)};
        auto info = make<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        info.setLayoutCount = static_cast<std::uint32_t>(sets.size());
        info.pSetLayouts = sets.data();
        info.pushConstantRangeCount = 1;
        info.pPushConstantRanges = &range;
        check(vkCreatePipelineLayout(device, &info, nullptr, &cloud_pipeline_layout), "vkCreatePipelineLayout");

        const VkVertexInputBindingDescription points{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_INSTANCE};
        const std::array<VkVertexInputAttributeDescription, 5> attributes{{
            {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, position)},
            {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, normal)},
            {2, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, uv)},
            {5, 0, VK_FORMAT_R16G16B16A16_UINT, offsetof(Vertex, joints)},
            {6, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vertex, weights)},
        }};
        auto input = make<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        input.vertexBindingDescriptionCount = 1;
        input.pVertexBindingDescriptions = &points;
        input.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(attributes.size());
        input.pVertexAttributeDescriptions = attributes.data();
        // Alpha keeps the product of what every point lets through.
        VkPipelineColorBlendAttachmentState attachment{};
        attachment.blendEnable = VK_TRUE;
        attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                                    VK_COLOR_COMPONENT_A_BIT;
        const auto vertex = load_shader(directory / "cloud.vert.spv"), fragment = load_shader(directory / "cloud.frag.spv");
        for (unsigned i = 0; i < 2; ++i) {
            const VkExtent2D extent{std::max(cloud_extent.width >> i, 1u), std::max(cloud_extent.height >> i, 1u)};
            const std::array to_scene{static_cast<float>(width) / static_cast<float>(extent.width),
                                      static_cast<float>(height) / static_cast<float>(extent.height)};
            const std::array<VkSpecializationMapEntry, 2> entries{{{0, 0, sizeof(float)}, {1, sizeof(float), sizeof(float)}}};
            const VkSpecializationInfo constants{2, entries.data(), sizeof(to_scene), to_scene.data()};
            create_quad_pipeline(cloud_pipelines[i], vertex, fragment, extent, attachment, cloud_pipeline_layout,
                                 std::nullopt, &input, &constants);
        }
        attachment = {};
        attachment.blendEnable = VK_TRUE;
        attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        create_quad_pipeline(cloud_compose_pipeline, load_shader(directory / "compose.vert.spv"),
                             load_shader(directory / "cloud_compose.frag.spv"), {width, height}, attachment,
                             cloud_pipeline_layout, false);
    }

    // Against the depth of the scene before its particles, between two parts of its pass.
    void record_clouds(VkCommandBuffer commands, const Frame& frame) {
        float fill = 0.f;
        for (const auto& run : frame.sparks_drawn) fill += run.fill;
        cloud_halved = fill > (cloud_halved ? .8f : 1.f) * cloud_fill;  // Without going back and forth.
        begin_screen_pass(commands, cloud, cloud_extent, VK_ATTACHMENT_LOAD_OP_CLEAR, cloud_pipelines[cloud_halved],
                          {{0.f, 0.f, 0.f, 1.f}});
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, cloud_pipeline_layout, 1, 1, &cloud_set, 0,
                                nullptr);
        for (const auto& run : frame.sparks_drawn) {
            ExtraPush push{ExtraShape::clouds, run.base, {}, {{{run.size, run.opacity}}}};
            vkCmdPushConstants(commands, cloud_pipeline_layout, both_stages, 0, sizeof(push), &push);
            vkCmdDraw(commands, 6, cloud_points[1], 0, cloud_points[0]);
        }
        vkCmdEndRendering(commands);
    }

    void compose_clouds(VkCommandBuffer commands) {
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, cloud_compose_pipeline);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, cloud_pipeline_layout, 1, 1, &cloud_set, 0,
                                nullptr);
        // How much of the image has the clouds, and the last texel of it.
        ExtraPush part{ExtraShape::clouds};
        for (unsigned axis = 0; axis < 2; ++axis) {
            const auto whole = axis ? cloud_extent.height : cloud_extent.width;
            const auto used = static_cast<float>(std::max(whole >> unsigned{cloud_halved}, 1u));
            part.values[0][axis] = used / static_cast<float>(whole);
            part.values[0][2 + axis] = (used - .5f) / static_cast<float>(whole);
        }
        vkCmdPushConstants(commands, cloud_pipeline_layout, both_stages, 0, sizeof(part), &part);
        vkCmdDraw(commands, 3, 1, 0, 0);
    }

    // --- Lens flare -----------------------------------------------------------

    void destroy_flare() {
        vkDestroyPipeline(device, std::exchange(flare_pipeline, {}), nullptr);
        vkDestroyPipelineLayout(device, std::exchange(flare_pipeline_layout, {}), nullptr);
        vkDestroyDescriptorPool(device, std::exchange(flare_pool, {}), nullptr);
        vkDestroyDescriptorSetLayout(device, std::exchange(flare_layout, {}), nullptr);
    }

    void create_flare(const std::filesystem::path& directory, const Scene& scene) {
        std::array<VkDescriptorImageInfo, flare_textures.size()> images;
        for (std::size_t i = 0; i < images.size(); ++i) {
            const auto image = flat_image(scene, flare_textures[i]);
            if (!image) return;  // ExtraDraws has already said so.
            images[i] = clamped(textures[*image].view);
        }
        if (!depth_sampled) fail("4x MSAA depth cannot be sampled");
        const auto count = static_cast<std::uint32_t>(images.size());
        const std::array<VkDescriptorSetLayoutBinding, 2> bindings{{
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, both_stages, nullptr},
            {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, count, both_stages, nullptr}}};
        auto layout = make<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        layout.bindingCount = static_cast<std::uint32_t>(bindings.size());
        layout.pBindings = bindings.data();
        check(vkCreateDescriptorSetLayout(device, &layout, nullptr, &flare_layout), "vkCreateDescriptorSetLayout");
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 + count};
        auto pool = make<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        pool.maxSets = pool.poolSizeCount = 1;
        pool.pPoolSizes = &size;
        check(vkCreateDescriptorPool(device, &pool, nullptr, &flare_pool), "vkCreateDescriptorPool");
        flare_set = allocate_set(flare_layout, flare_pool);
        const auto depths = clamped(depth.view);
        std::array<VkWriteDescriptorSet, 2> writes;
        writes.fill(make<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET));
        for (std::uint32_t i = 0; i < 2; ++i) {
            writes[i].dstSet = flare_set;
            writes[i].dstBinding = i;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        }
        writes[0].descriptorCount = 1;
        writes[0].pImageInfo = &depths;
        writes[1].descriptorCount = count;
        writes[1].pImageInfo = images.data();
        vkUpdateDescriptorSets(device, 2, writes.data(), 0, nullptr);

        const std::array sets{frame_layout, flare_layout};
        const VkPushConstantRange range{both_stages, 0, sizeof(ExtraPush)};
        auto info = make<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        info.setLayoutCount = static_cast<std::uint32_t>(sets.size());
        info.pSetLayouts = sets.data();
        info.pushConstantRangeCount = 1;
        info.pPushConstantRanges = &range;
        check(vkCreatePipelineLayout(device, &info, nullptr, &flare_pipeline_layout), "vkCreatePipelineLayout");
        VkPipelineColorBlendAttachmentState attachment{};
        attachment.blendEnable = VK_TRUE;
        attachment.srcColorBlendFactor = attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        attachment.dstColorBlendFactor = attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        create_quad_pipeline(flare_pipeline, load_shader(directory / "flare.vert.spv"),
                             load_shader(directory / "flare.frag.spv"), {width, height}, attachment,
                             flare_pipeline_layout);
    }

    bool flares(const Frame& frame) const noexcept { return flare_pipeline && frame.flare; }

    // Over the resolve, since the flare needs the finished depth. It leaves that image
    // readable, for the depth of field of record_output() too.
    void record_flare(VkCommandBuffer commands, const FrameSlot& slot, const Frame& frame) {
        if (!flares(frame)) return;
        constexpr auto output = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto color_write = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        constexpr auto attachment = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        transition(commands, {
            image_barrier(color.image, VK_IMAGE_ASPECT_COLOR_BIT, attachment, attachment, output, color_write, output,
                          VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | color_write),
            image_barrier(depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, attachment, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
                          depth_stages, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                          VK_ACCESS_2_SHADER_SAMPLED_READ_BIT)});
        begin_screen_pass(commands, color, {width, height}, VK_ATTACHMENT_LOAD_OP_LOAD, flare_pipeline);
        const std::array sets{slot.set, flare_set};
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, flare_pipeline_layout, 0, 2, sets.data(), 0,
                                nullptr);
        ExtraPush push{};
        push.base = frame.flare;
        vkCmdPushConstants(commands, flare_pipeline_layout, both_stages, 0, sizeof(push), &push);
        const auto pieces = static_cast<std::uint32_t>(std::clamp(frame.units[frame.flare - max_bones][6], 0.f, 9.f));
        vkCmdDraw(commands, 6, 2 + pieces, 0, 0);
        vkCmdEndRendering(commands);
    }

    // --- Screen passes --------------------------------------------------------

    void destroy_screen() {
        for (VkPipeline* pipeline : {&screen_pipeline, &glow_pipeline, &output_pipeline, &focus_pipeline}) {
            vkDestroyPipeline(device, *pipeline, nullptr);
            *pipeline = VK_NULL_HANDLE;
        }
        vkDestroyPipelineLayout(device, std::exchange(screen_pipeline_layout, {}), nullptr);
        vkDestroyDescriptorPool(device, std::exchange(screen_pool, {}), nullptr);
        vkDestroyDescriptorSetLayout(device, std::exchange(screen_layout, {}), nullptr);
        for (Target* target : {&echo_image, &displayed, &lit, &glow[0], &glow[1]}) destroy(*target);
    }

    void bind_screen(VkDescriptorSet& set, std::initializer_list<VkDescriptorImageInfo> images) {
        set = allocate_set(screen_layout, screen_pool);
        auto write = make<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
        write.dstSet = set;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        for (const auto& image : images) {
            write.pImageInfo = &image;
            vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
            ++write.dstBinding;
        }
    }

    VkDescriptorImageInfo clamped(VkImageView view) const {
        return {history_sampler, view, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL};
    }

    void create_focus(const std::filesystem::path& directory) {
        if (!depth_sampled) fail("4x MSAA depth cannot be sampled");
        const VkExtent2D extent{width, height};
        create_target(lit, color_format, extent, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT);
        const std::array sources{lit.view, displayed.view};
        for (unsigned i = 0; i < 2; ++i) {
            bind_screen(focus_sets[i], {clamped(sources[i]), clamped(depth.view)});
            bind_screen(blur_sets[i], {clamped(lit.view), clamped(glow[0].view), waves[i]});
        }
        create_screen_pipeline(focus_pipeline, load_shader(directory / "compose.vert.spv"),
                               load_shader(directory / "focus.frag.spv"), extent, false);
    }

    void create_screen(const std::filesystem::path& directory, const Scene& scene) {
        const VkExtent2D extent{width, height};
        glow_extent = {std::max(1u, static_cast<std::uint32_t>(std::uint64_t{width} * bloom_rows / height)),
                       bloom_rows};
        create_target(echo_image, color_format, extent, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT);
        create_target(displayed, color_format, extent, resolved_usage, VK_IMAGE_ASPECT_COLOR_BIT);
        for (Target& target : glow)
            create_target(target, color_format, glow_extent,
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);

        std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
        for (std::uint32_t i = 0; i < bindings.size(); ++i)
            bindings[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        auto layout = make<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        layout.bindingCount = static_cast<std::uint32_t>(bindings.size());
        layout.pBindings = bindings.data();
        check(vkCreateDescriptorSetLayout(device, &layout, nullptr, &screen_layout), "vkCreateDescriptorSetLayout");

        constexpr std::uint32_t set_count = 10;  // Four for create_focus().
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                        set_count * static_cast<std::uint32_t>(bindings.size())};
        auto pool = make<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        pool.maxSets = set_count;
        pool.poolSizeCount = 1;
        pool.pPoolSizes = &size;
        check(vkCreateDescriptorPool(device, &pool, nullptr, &screen_pool), "vkCreateDescriptorPool");
        for (unsigned i = 0; i < 2; ++i)
            waves[i] = {texture_sampler, textures.at(scene.screen_textures[i]).view, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL};
        bind_screen(screen_set, {clamped(echo_image.view),
                                 {texture_sampler, textures.at(scene.screen_textures[2]).view,
                                  VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL}});
        bind_screen(reduce_set, {clamped(color.view)});
        for (unsigned i = 0; i < 2; ++i) {
            bind_screen(glow_sets[i], {clamped(glow[i].view)});
            bind_screen(output_sets[i], {clamped(color.view), clamped(glow[0].view), waves[i]});
        }

        const VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, screen_push_bytes};
        auto pipeline_info = make<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        pipeline_info.setLayoutCount = 1;
        pipeline_info.pSetLayouts = &screen_layout;
        pipeline_info.pushConstantRangeCount = 1;
        pipeline_info.pPushConstantRanges = &range;
        check(vkCreatePipelineLayout(device, &pipeline_info, nullptr, &screen_pipeline_layout), "vkCreatePipelineLayout");
        const VkShaderModule vertex = load_shader(directory / "compose.vert.spv");
        create_screen_pipeline(screen_pipeline, vertex, load_shader(directory / "screen.frag.spv"), extent, true);
        create_screen_pipeline(glow_pipeline, vertex, load_shader(directory / "glow.frag.spv"), glow_extent, false);
        create_screen_pipeline(output_pipeline, vertex, load_shader(directory / "output.frag.spv"), extent, false);
    }

    // One triangle over a 1x color target, with no geometry or depth.
    void create_screen_pipeline(VkPipeline& pipeline, VkShaderModule vertex, VkShaderModule fragment,
                                VkExtent2D extent, bool blended) {
        VkPipelineColorBlendAttachmentState attachment{};
        attachment.blendEnable = blended;
        attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        create_quad_pipeline(pipeline, vertex, fragment, extent, attachment, screen_pipeline_layout);
    }

    // Triangles that the vertex shader makes on its own: over a 1x color target, or inside
    // of the scene if `solid` says whether they write its depth.
    void create_quad_pipeline(VkPipeline& pipeline, VkShaderModule vertex, VkShaderModule fragment, VkExtent2D extent,
                              VkPipelineColorBlendAttachmentState attachment, VkPipelineLayout layout,
                              std::optional<bool> solid = std::nullopt,
                              const VkPipelineVertexInputStateCreateInfo* vertices = nullptr,
                              const VkSpecializationInfo* constants = nullptr) {
        std::array<VkPipelineShaderStageCreateInfo, 2> stages;
        stages.fill(make<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO));
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vertex;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fragment;
        stages[0].pName = stages[1].pName = "main";
        stages[1].pSpecializationInfo = constants;
        const auto input = make<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        auto assembly = make<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        const VkViewport viewport{0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height),
                                  0.0f, 1.0f};
        const VkRect2D scissor{{0, 0}, extent};
        auto view = make<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
        view.viewportCount = view.scissorCount = 1;
        view.pViewports = &viewport;
        view.pScissors = &scissor;
        auto raster = make<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_NONE;
        raster.lineWidth = 1.0f;
        auto samples = make<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
        samples.rasterizationSamples = solid ? scene_samples : VK_SAMPLE_COUNT_1_BIT;
        auto depth_state = make<VkPipelineDepthStencilStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
        depth_state.depthTestEnable = VK_TRUE;
        depth_state.depthWriteEnable = solid.value_or(false);
        depth_state.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        if (!attachment.colorWriteMask) {
            attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
            if (!attachment.blendEnable) attachment.colorWriteMask |= VK_COLOR_COMPONENT_A_BIT;
        }
        auto blend = make<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
        blend.attachmentCount = 1;
        blend.pAttachments = &attachment;
        auto rendering = make<VkPipelineRenderingCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &color_format;
        if (solid) rendering.depthAttachmentFormat = depth_format;

        auto info = make<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
        info.pNext = &rendering;
        info.stageCount = static_cast<std::uint32_t>(stages.size());
        info.pStages = stages.data();
        info.pVertexInputState = vertices ? vertices : &input;
        info.pInputAssemblyState = &assembly;
        info.pViewportState = &view;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &samples;
        info.pColorBlendState = &blend;
        if (solid) info.pDepthStencilState = &depth_state;
        info.layout = layout;
        check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline),
              "vkCreateGraphicsPipelines");
    }

    // The image that reaches the window, a capture or the borrower.
    const Target& result() const { return output_pipeline ? displayed : color; }

    // --- Presentation ---------------------------------------------------------

    VkExtent2D window_size() const {
        int w{}, h{};
        if (!SDL_GetWindowSizeInPixels(desktop, &w, &h) || w < 1 || h < 1) return {};
        return {static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h)};
    }

    // Also replaces a swapchain the window system declared out of date. Returns false,
    // leaving it stale, while the window has no area (minimized on some systems).
    bool create_swapchain() {
        VkSurfaceCapabilitiesKHR capabilities;
        check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &capabilities),
              "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
        if (!(capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
            fail("the window cannot receive transfers");
        }
        const auto formats = enumerate<VkSurfaceFormatKHR>(
            "vkGetPhysicalDeviceSurfaceFormatsKHR", [&](std::uint32_t* count, VkSurfaceFormatKHR* out) {
                return vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, count, out);
            });
        // UNORM output: the shader's values reach the screen without a gamma conversion.
        const auto format = std::ranges::find_if(formats, [](const VkSurfaceFormatKHR& candidate) {
            return candidate.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
                   (candidate.format == VK_FORMAT_B8G8R8A8_UNORM || candidate.format == VK_FORMAT_R8G8B8A8_UNORM);
        });
        if (format == formats.end()) fail("the window has no 8-bit UNORM format");

        // Wayland leaves the extent to the application; X11 dictates the window size.
        VkExtent2D extent = capabilities.currentExtent;
        if (extent.width == std::numeric_limits<std::uint32_t>::max()) {
            extent = window_size();
            if (!extent.width || !extent.height) return false;
            extent.width = std::clamp(extent.width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width);
            extent.height = std::clamp(extent.height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height);
        }
        if (extent.width == 0 || extent.height == 0) return false;
        std::uint32_t image_count = std::max(capabilities.minImageCount, 3u);
        if (capabilities.maxImageCount != 0) image_count = std::min(image_count, capabilities.maxImageCount);

        auto info = make<VkSwapchainCreateInfoKHR>(VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);
        info.surface = surface;
        info.minImageCount = image_count;
        info.imageFormat = format->format;
        info.imageColorSpace = format->colorSpace;
        info.imageExtent = extent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.preTransform = capabilities.currentTransform;
        info.compositeAlpha = capabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                  ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                  : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        info.clipped = VK_TRUE;
        info.oldSwapchain = swapchain;
        check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
        VkSwapchainKHR created{};
        check(vkCreateSwapchainKHR(device, &info, nullptr, &created), "vkCreateSwapchainKHR");
        if (swapchain) vkDestroySwapchainKHR(device, swapchain, nullptr);
        swapchain = created;
        swapchain_extent = extent;
        swapchain_images = enumerate<VkImage>("vkGetSwapchainImagesKHR", [&](std::uint32_t* count, VkImage* out) {
            return vkGetSwapchainImagesKHR(device, swapchain, count, out);
        });
        for (VkSemaphore semaphore : rendered) vkDestroySemaphore(device, semaphore, nullptr);
        rendered.clear();
        rendered.resize(swapchain_images.size());
        for (VkSemaphore& semaphore : rendered) semaphore = create_semaphore();
        swapchain_stale = false;
        return true;
    }

    // Returns false when the window gives no image now. `signal` is then left unsignaled.
    bool acquire(VkSemaphore signal, std::uint32_t& image) {
        const auto size = window_size();
        if (size.width != swapchain_extent.width || size.height != swapchain_extent.height)
            swapchain_stale = true;
        for (int attempt = 0; attempt < 3; ++attempt) {
            if (swapchain_stale && !create_swapchain()) break;
            const VkResult result =
                vkAcquireNextImageKHR(device, swapchain, acquire_timeout_ns, signal, VK_NULL_HANDLE, &image);
            if (result == VK_TIMEOUT || result == VK_NOT_READY) return false;
            if (result != VK_ERROR_OUT_OF_DATE_KHR) {
                check(result, "vkAcquireNextImageKHR");
                return true;
            }
            swapchain_stale = true;
        }
        SDL_DelayNS(acquire_timeout_ns);  // Every skipped frame is this slow, never a fast one.
        return false;
    }

    void present(std::uint32_t image) {
        auto info = make<VkPresentInfoKHR>(VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
        info.waitSemaphoreCount = 1;
        info.pWaitSemaphores = &rendered[image];
        info.swapchainCount = 1;
        info.pSwapchains = &swapchain;
        info.pImageIndices = &image;
        const VkResult result = vkQueuePresentKHR(queue, &info);
        if (result == VK_ERROR_OUT_OF_DATE_KHR) {
            swapchain_stale = true;  // Replaced by the next draw, if there is one.
        } else {
            check(result, "vkQueuePresentKHR");
        }
    }

    // --- Frame ----------------------------------------------------------------

    void begin(FrameSlot& slot) {
        check(vkResetCommandPool(device, slot.pool, 0), "vkResetCommandPool");
        auto info = make<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(slot.commands, &info), "vkBeginCommandBuffer");
    }

    void submit(FrameSlot& slot, VkSemaphore wait_for, VkSemaphore signal, const BorrowedDevice* lender = nullptr) {
        auto commands = make<VkCommandBufferSubmitInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO);
        commands.commandBuffer = slot.commands;
        auto acquired = make<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
        acquired.semaphore = wait_for;
        acquired.stageMask = transfer_stage;  // Only the final blit touches the swapchain image.
        auto finished = make<VkSemaphoreSubmitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO);
        finished.semaphore = signal;
        finished.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        auto info = make<VkSubmitInfo2>(VK_STRUCTURE_TYPE_SUBMIT_INFO_2);
        info.waitSemaphoreInfoCount = wait_for ? 1 : 0;
        info.pWaitSemaphoreInfos = &acquired;
        info.commandBufferInfoCount = 1;
        info.pCommandBufferInfos = &commands;
        info.signalSemaphoreInfoCount = signal ? 1 : 0;
        info.pSignalSemaphoreInfos = &finished;
        check(vkResetFences(device, 1, &slot.done), "vkResetFences");
        if (lender && lender->dispatch) {
            const auto result = lender->dispatch(lender->dispatch_context, vkQueueSubmit2, &info, slot.done);
            if (result != VK_SUCCESS) throw VulkanError(result, "upload dispatch");
        } else {
            check(vkQueueSubmit2(queue, 1, &info, slot.done), "vkQueueSubmit2");
        }
    }

    VkResult wait_fence(const FrameSlot& slot) {
        return vkWaitForFences(device, 1, &slot.done, VK_TRUE, std::numeric_limits<std::uint64_t>::max());
    }

    void wait(const FrameSlot& slot) {
        const auto result = wait_fence(slot);
        if (result != VK_SUCCESS) throw VulkanError(result, "vkWaitForFences");
    }

    void wait_upload(const FrameSlot& slot) {
        // A wait error does not retire submitted work. Keep the constructor's
        // resources live until the fence signals or the device is lost.
        auto result = wait_fence(slot);
        while (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) {
            result = vkGetFenceStatus(device, slot.done);
            if (result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST) break;
            SDL_Delay(16);  // Back off if the driver returns errors immediately.
            result = wait_fence(slot);
        }
        if (result == VK_ERROR_DEVICE_LOST) throw VulkanError(result, "upload fence");
    }

    void transition(VkCommandBuffer commands, std::initializer_list<VkImageMemoryBarrier2> barriers) {
        auto info = make<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
        info.imageMemoryBarrierCount = static_cast<std::uint32_t>(barriers.size());
        info.pImageMemoryBarriers = barriers.begin();
        vkCmdPipelineBarrier2(commands, &info);
    }

    void memory_barrier(VkCommandBuffer commands, const VkMemoryBarrier2& barrier) {
        auto info = make<VkDependencyInfo>(VK_STRUCTURE_TYPE_DEPENDENCY_INFO);
        info.memoryBarrierCount = 1;
        info.pMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(commands, &info);
    }

    InstanceRange visible_instances(const DrawCall& call, const CullBatch& batch, const ClipVolume& volume,
                                    CullGaps<max_extra_draws>& selected) const {
        const auto planes = clipped_planes(batch.bounds, volume, clip_planes);
        if (planes == outside_clip) return {};
        if (!planes || !batch.box_count) return {call.first_instance, call.instance_count};

        InstanceRange visible{};
        const auto triangles_per_instance = call.index_count / 3;
        CullGaps<max_gaps_per_batch> gaps;
        std::uint32_t start = call.first_instance;
        std::uint32_t remaining = call.instance_count;
        for (const Bounds& box : std::span(cull_boxes).subspan(batch.first_box, batch.box_count)) {
            const auto count = std::min(batch.instances_per_box, remaining);
            if (clipped_planes(box, volume, planes) != outside_clip) {
                if (visible.count) {
                    const auto first = visible.first + visible.count;
                    const auto triangles = std::uint64_t{start - first} * triangles_per_instance;
                    if (triangles >= cull_batch_triangles)
                        gaps.add({triangles, call.cull, first, start});
                } else {
                    visible.first = start;
                }
                visible.count = start + count - visible.first;
            }
            start += count;
            remaining -= count;
        }
        // Each interior gap costs one extra draw. A lower-ranked gap in
        // this batch cannot beat its seven retained gaps under the same cap.
        for (const auto& gap : gaps.gaps()) selected.add(gap);
        return visible;
    }

    void select_cull_gaps(FrameSlot& slot, bool shadow_pass, const ClipVolume& volume,
                          CullGaps<max_extra_draws>& selected) const {
        for (std::size_t i = 0; i < cull_batches.size(); ++i) {
            const auto& batch = cull_batches[i];
            const auto& call = draws[batch.draw_index];
            if (shadow_pass && !call.casts_shadow()) continue;
            if (call.weapon && call.weapon != slot.weapon) continue;
            slot.visible_static[i] = visible_instances(call, batch, volume, selected);
        }

        // Emit the winners in their original batch and instance order.
        auto gaps = selected.gaps();
        std::make_heap(gaps.begin(), gaps.end(), gap_in_draw_order);
        std::sort_heap(gaps.begin(), gaps.end(), gap_in_draw_order);
    }

    void draw_batches(VkCommandBuffer commands, Layer layer, FrameSlot& slot,
                      const Frame& frame, const Mat4& clip, bool& crowd_bound) {
        const bool shadow_pass = layer == Layer::shadow;
        const bool reflected = layer == Layer::reflection;
        CullGaps<max_extra_draws> selected;
        std::span<const CullGap> omitted;
        std::span<const InstanceRange> visible_static;
        auto volume = clip_volume(clip);
        if (volume && reflected) {
            // Compose the clip planes with the shader's y -> 2h - y.
            const double twice_height = 2. * slot.water_height;
            for (auto& plane : *volume) {
                plane.equation[3] += twice_height * plane.equation[1];
                plane.equation[1] = -plane.equation[1];
                plane.magnitude[3] += std::abs(twice_height) * plane.magnitude[1];
            }
        }
        if (volume && layer != Layer::translucent && !cull_batches.empty()) {
            select_cull_gaps(slot, shadow_pass, *volume, selected);
            omitted = selected.gaps();
            if (!borrowed)
                for (const auto& gap : omitted) split_triangles += gap.triangles;
            visible_static = slot.visible_static;
        }
        VkPipeline bound_pipeline{};
        VkDescriptorSet bound_material{};
        MaterialPush pushed{std::numeric_limits<std::uint32_t>::max()};
        auto batches = std::span<const DrawCall>(draws);
        if (layer == Layer::backdrop) batches = batches.first(first_translucent);
        if (layer == Layer::translucent) batches = batches.subspan(first_translucent);
        for (const DrawCall& call : batches) {
            if (shadow_pass ? !call.casts_shadow() : call.shadow_only) continue;
            if ((shadow_pass || reflected) && call.translucent) continue;
            if (reflected && call.kind != Kind::terrain && call.kind != Kind::prop) continue;
            if (reflected && call.fading) continue;
            if (call.weapon && call.weapon != slot.weapon) continue;
            const bool is_crowd = call.crowd != 0;
            if (!slot.draw_player && call.kind == Kind::actor && !is_crowd) continue;
            InstanceRange instances{call.first_instance, call.instance_count}, rest{};
            if (is_crowd) {
                instances = frame.ranges[call.crowd - 1];
                if (shadow_pass) instances.count -= instances.shadowless;
                if (volume && call.box[1][3] > 0.f &&
                    std::uint64_t{call.index_count / 3} * instances.count >= cull_batch_triangles) {
                    rest = instances;
                    instances = next_visible(call, frame.placements, *volume, rest);
                }
            } else if (!visible_static.empty() && call.cull) {
                instances = visible_static[call.cull - 1];
            }
            if (!instances.count) continue;
            if (is_crowd != crowd_bound) {
                const VkBuffer buffer = is_crowd ? slot.frame_data.handle : geometry.handle;
                const VkDeviceSize offset = is_crowd ? storage_bytes() : instance_offset;
                vkCmdBindVertexBuffers(commands, 1, 1, &buffer, &offset);
                crowd_bound = is_crowd;
            }
            const VkPipeline pipeline = shadow_pass ? shadow_pipeline
                                        : reflected ? reflection_pipeline
                                        : (call.kind == Kind::sky || call.fading || call.translucent) ? alpha_pipeline
                                        : opaque_pipeline;
            if (pipeline != bound_pipeline) {
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
                bound_pipeline = pipeline;
            }
            if (call.material != bound_material) {
                vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 1, 1,
                                        &call.material, 0, nullptr);
                bound_material = call.material;
            }
            const auto style = call.push();
            if (style != pushed) {
                vkCmdPushConstants(commands, pipeline_layout, both_stages, 0, sizeof(style), &style);
                pushed = style;
            }
            const auto emit = [&](std::uint32_t first, std::uint32_t end) {
                // The colour passes leave out what a fading range draws.
                if (!is_crowd && !shadow_pass && !reflected) {
                    for (auto i = std::ranges::lower_bound(frame.veiled, first);
                         i != frame.veiled.end() && *i < end; ++i) {
                        if (*i > first)
                            vkCmdDrawIndexed(commands, call.index_count, *i - first, call.first_index, 0, first);
                        first = *i + 1;
                    }
                }
                if (end > first) vkCmdDrawIndexed(commands, call.index_count, end - first, call.first_index, 0, first);
            };
            const auto end = instances.first + instances.count;
            while (!omitted.empty() && omitted.front().batch == call.cull) {
                emit(instances.first, omitted.front().first);
                instances.first = omitted.front().end;
                omitted = omitted.subspan(1);
            }
            emit(instances.first, end);
            while (rest.count) {
                const auto run = next_visible(call, frame.placements, *volume, rest);
                if (run.count) vkCmdDrawIndexed(commands, call.index_count, run.count, call.first_index, 0, run.first);
            }
        }
    }

    // Neither vertex buffers nor the index buffer take part, so their bindings stay.
    void draw_extras(VkCommandBuffer commands, std::span<const ExtraRun> runs) {
        if (!stone_pipeline) return;  // The last one to be created.
        VkPipeline active{};
        VkDescriptorSet bound{};
        for (const auto& run : runs) {
            const auto& draw = particle_draws[run.texture];
            const bool shafts = run.push.shape == ExtraShape::shaft;
            const bool volume = !shafts && draw.particle_volume;
            if (run.solid && !volume) continue;
            const auto pipeline = run.solid ? stone_pipeline :
                                  sheet(run) ? liquid_pipelines[run.push.shape == ExtraShape::liquid] :
                                  extra_pipelines[volume][run.blend];
            if (!pipeline) continue;
            if (active != pipeline) {
                active = pipeline;
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            }
            const auto material = shafts ? shaft_set : draw.material;
            if (bound != material) {
                bound = material;
                vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 1, 1, &bound, 0,
                                        nullptr);
            }
            vkCmdPushConstants(commands, pipeline_layout, both_stages, 0, sizeof(run.push), &run.push);
            vkCmdDraw(commands, 6, run.count, 0, run.first);
        }
    }

    // The rigid effects of the opaque list, or the blended ones that follow them.
    static std::span<const EffectRun> effect_meshes(const Frame& frame, bool opaque) noexcept {
        const auto runs = frame.effects_drawn;
        const auto split = static_cast<std::size_t>(
            std::ranges::find(runs, false, &EffectRun::opaque) - runs.begin());
        return opaque ? runs.first(split) : runs.subspan(split);
    }

    void draw_meshes(VkCommandBuffer commands, std::span<const EffectRun> runs, const auto& emit) {
        MaterialPush kind{static_cast<std::uint32_t>(Kind::effect)};
        auto flags = std::numeric_limits<std::uint32_t>::max();
        std::optional<EffectCull> previous_cull;
        for (const auto& run : runs) {
            if (previous_cull != run.cull) {
                // The mesh pipeline uses clockwise front faces.
                const auto mode = run.cull == EffectCull::clockwise ? VK_CULL_MODE_FRONT_BIT :
                                  run.cull == EffectCull::counter_clockwise ? VK_CULL_MODE_BACK_BIT :
                                  VK_CULL_MODE_NONE;
                vkCmdSetCullMode(commands, mode);
                previous_cull = run.cull;
            }
            kind.flags = run.sampling;
            if (flags != kind.flags) {
                vkCmdPushConstants(commands, pipeline_layout, both_stages, 0, sizeof(kind), &kind);
                flags = kind.flags;
            }
            const auto depth = static_cast<std::size_t>(run.depth ? EffectDepth::enabled : EffectDepth::disabled);
            emit(mesh_draws[run.model], run.opaque ? solid_pipelines[depth] :
                 mesh_pipelines[depth][static_cast<std::size_t>(run.blend)], run.first, run.count);
        }
    }

    // Over the opaque scenery and under the marks, the water and everything that blends.
    void draw_solids(VkCommandBuffer commands, const Frame& frame, bool& crowd_bound) {
        const auto runs = effect_meshes(frame, true);
        if (runs.empty()) return;
        if (crowd_bound) {
            vkCmdBindVertexBuffers(commands, 1, 1, &geometry.handle, &instance_offset);
            crowd_bound = false;
        }
        draw_meshes(commands, runs, [&](const DrawCall& call, VkPipeline pipeline, unsigned first, unsigned count) {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 1, 1,
                                    &call.material, 0, nullptr);
            vkCmdDrawIndexed(commands, call.index_count, count, call.first_index, 0, first);
        });
    }

    void draw_effects(VkCommandBuffer commands, const Frame& frame, HistoryFrame& history,
                      std::uint32_t strips, bool& crowd_bound) {
        const auto meshes = effect_meshes(frame, false);
        const auto runs = frame.particles_drawn;
        if (meshes.empty() && runs.empty() && !strips && !frame.weather_count) return;
        if (crowd_bound) {
            vkCmdBindVertexBuffers(commands, 1, 1, &geometry.handle, &instance_offset);
            crowd_bound = false;
        }
        VkDescriptorSet bound{};
        VkPipeline active{};
        const auto emit = [&](const DrawCall& call, VkPipeline pipeline, unsigned first, unsigned count) {
            if (active != pipeline) {
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
                active = pipeline;
            }
            if (bound != call.material) {
                bound = call.material;
                vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 1, 1,
                                        &bound, 0, nullptr);
            }
            vkCmdDrawIndexed(commands, call.index_count, count, call.first_index, 0, first);
        };
        draw_meshes(commands, meshes, emit);
        // The second world pass closes with particles. Only consecutive
        // identical runs may be combined, since alpha and additive draws
        // do not commute. SimpleTrail belongs to the following pass.
        if (!runs.empty()) {
            MaterialPush kind{static_cast<std::uint32_t>(Kind::particle)};
            auto pushed_flags = std::numeric_limits<std::uint32_t>::max();
            for (const auto& run : runs) {
                if (run.history) {
                    if (!history.readable) {
                        history.report.skipped += run.count;
                        continue;
                    }
                    history.report.drawn += run.count;
                }
                kind.flags = run.history ? (run.repeat_history ? 3u : 1u) : 0u;
                if (kind.flags != pushed_flags) {
                    vkCmdPushConstants(commands, pipeline_layout, both_stages, 0, sizeof(kind), &kind);
                    pushed_flags = kind.flags;
                }
                const auto& draw = particle_draws[run.texture];
                VkPipeline pipeline;
                if (run.blend >= ParticleBlend::reverse_one) {
                    const auto index = static_cast<unsigned>(run.blend) - mission::kFirstExtendedBlend;
                    pipeline = particle_variants[draw.particle_volume][index];
                } else if (run.blend == ParticleBlend::add)
                    pipeline = draw.particle_volume ? volume_add_pipeline : add_pipeline;
                else if (run.blend == ParticleBlend::add_scaled)
                    pipeline = draw.particle_volume ? volume_additive_pipeline : trail_pipeline;
                else
                    pipeline = draw.particle_volume ? volume_alpha_pipeline : alpha_pipeline;
                emit(draw, pipeline, run.first, run.count);
            }
        }
        if (strips) {
            const auto style = trail_draw.push();
            vkCmdPushConstants(commands, pipeline_layout, both_stages, 0, sizeof(style), &style);
            emit(trail_draw, trail_pipeline, 0, strips);
        }
        // Late sweep: rain triangles, the blizzard screen strip and area fog.
        // Keep their submission order. Alpha blending and depth tests match
        // the captured state, and these passes never write depth.
        for (unsigned i = 0; i < frame.weather_count; ++i) {
            const auto& run = frame.weather[i];
            const bool rain = run.kind == mission::WeatherKind::rain;
            const auto type = rain ? Kind::rain : run.kind == mission::WeatherKind::snow ?
                              Kind::snow : Kind::area_fog;
            MaterialPush push{static_cast<std::uint32_t>(type)};
            push.flags = run.base;
            push.opacity = run.threshold;
            push.specular_power = static_cast<float>(run.clamp);
            push.light.ambient = run.factor;
            push.light.parameters = run.particle_info;
            vkCmdPushConstants(commands, pipeline_layout, both_stages, 0, sizeof(push), &push);
            const auto cull = run.cull == EffectCull::clockwise ? VK_CULL_MODE_FRONT_BIT :
                              run.cull == EffectCull::counter_clockwise ? VK_CULL_MODE_BACK_BIT :
                              VK_CULL_MODE_NONE;
            vkCmdSetCullMode(commands, cull);
            const auto depth = run.depth ? EffectDepth::enabled : EffectDepth::disabled;
            const auto& variants = mesh_pipelines[static_cast<std::size_t>(depth)];
            auto draw = particle_draws[run.texture];
            if (rain) draw.index_count = 3;
            emit(draw, variants[static_cast<std::size_t>(run.blend)], 0, run.count);
        }
    }

    void draw_water(VkCommandBuffer commands, const FrameSlot& slot, bool& crowd_bound) {
        if (slot.visible_water.empty()) return;
        if (crowd_bound) {
            vkCmdBindVertexBuffers(commands, 1, 1, &geometry.handle, &instance_offset);
            crowd_bound = false;
        }
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, ocean_pipeline);
        const MaterialPush kind{static_cast<std::uint32_t>(Kind::water)};
        vkCmdPushConstants(commands, pipeline_layout, both_stages, 0, sizeof(kind), &kind);
        VkDescriptorSet bound{};
        for (const auto index : slot.visible_water) {
            const auto& call = water[index].draw;
            if (bound != call.material) {
                bound = call.material;
                vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 1, 1,
                                        &bound, 0, nullptr);
            }
            vkCmdDrawIndexed(commands, call.index_count, 1, call.first_index, 0, call.first_instance);
        }
    }

    void draw_glass(VkCommandBuffer commands, const FrameSlot& slot,
                    std::span<const InstanceRange> ranges, bool& crowd_bound) {
        const auto draw = [&](const DrawCall& call, VkPipeline pipeline) {
            if (!call.crowd || !pipeline) return;
            const auto instances = ranges[call.crowd - 1];
            if (!instances.count) return;
            if (!crowd_bound) {
                const VkDeviceSize offset = storage_bytes();
                vkCmdBindVertexBuffers(commands, 1, 1, &slot.frame_data.handle, &offset);
                crowd_bound = true;
            }
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 1, 1,
                                    &call.material, 0, nullptr);
            const auto kind = call.push();
            vkCmdPushConstants(commands, pipeline_layout, both_stages, 0, sizeof(kind), &kind);
            vkCmdDrawIndexed(commands, call.index_count, instances.count, call.first_index, 0, instances.first);
        };
        draw(glass_draw, glass_pipeline);
        draw(ryvius_draw, ryvius_pipeline);
        for (const bool layer : {false, true})
            for (const auto& call : orb_draws)
                if ((call.translucent || call.fading) == layer) draw(call, orb_pipelines[layer]);
    }

    void render_pass(VkCommandBuffer commands, Layer layer, FrameSlot& slot,
                     const Frame& frame, HistoryFrame& history, bool& crowd_bound) {
        const bool shadow_pass = layer == Layer::shadow;
        const bool reflected = layer == Layer::reflection;
        const bool refract = layer == Layer::backdrop;
        const bool translucent = layer == Layer::translucent;
        const auto load = translucent ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        auto depth_attachment = make<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        depth_attachment.imageView = shadow_pass ? shadow.view : reflected ? reflection_depth.view : depth.view;
        depth_attachment.imageLayout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        depth_attachment.loadOp = load;
        const bool sampled = !reflected && (focuses(frame) || flares(frame));
        depth_attachment.storeOp = shadow_pass || refract || sampled ? VK_ATTACHMENT_STORE_OP_STORE :
                                                            VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth_attachment.clearValue.depthStencil = {1.0f, 0};
        auto color_attachment = make<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        color_attachment.imageView = reflected ? reflection.view : multisampled.view;
        color_attachment.imageLayout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        if (!reflected) {
            color_attachment.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
            color_attachment.resolveImageView = refract ? backdrop.view : color.view;
            color_attachment.resolveImageLayout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        }
        color_attachment.loadOp = load;
        color_attachment.storeOp = refract || reflected ? VK_ATTACHMENT_STORE_OP_STORE :
                                                         VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color_attachment.clearValue.color = reflected ? reflection_clear : sky_color;

        auto info = make<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
        info.renderArea.extent = shadow_pass ? VkExtent2D{shadow_size, shadow_size} :
                                 reflected ? reflection_extent : VkExtent2D{width, height};
        info.layerCount = 1;
        info.colorAttachmentCount = shadow_pass ? 0 : 1;
        info.pColorAttachments = &color_attachment;
        info.pDepthAttachment = &depth_attachment;
        // 8224B310 copies the scene between its particles and the effects of the manager, and
        // the blades and the liquids bend that copy. Here the pass resolves it and goes on after
        // it. The points of the clouds are a blended object of the scene (8224C190), so they go
        // under the particles and into that copy. They need the depth so far.
        const bool effects = layer == Layer::scene || translucent;
        const bool ripples = effects && std::ranges::any_of(frame.extras_drawn, [&](const ExtraRun& run) {
            return run.push.shape == ExtraShape::ripple ||
                   (sheet(run) && liquid_pipelines[run.push.shape == ExtraShape::liquid]);
        });
        const bool clouds = effects && cloud_compose_pipeline && !frame.sparks_drawn.empty();
        const auto color_resolve = color_attachment.resolveMode;
        const auto depth_store = depth_attachment.storeOp, color_store = color_attachment.storeOp;
        constexpr auto attachment = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        constexpr auto fragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto output = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto color_write = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        constexpr auto color_access = color_write | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT;
        constexpr auto depth_write = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        constexpr auto read_only = VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
        constexpr auto sampled_read = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        // Where the next part of the pass resolves, if anywhere, and whether it is the last one.
        const auto aim = [&](VkImageView resolved, bool last) {
            color_attachment.resolveMode = resolved ? color_resolve : VK_RESOLVE_MODE_NONE;
            color_attachment.resolveImageView = resolved;
            color_attachment.storeOp = last ? color_store : VK_ATTACHMENT_STORE_OP_STORE;
            depth_attachment.storeOp = last ? depth_store : VK_ATTACHMENT_STORE_OP_STORE;
        };
        const auto go_on = [&](bool depth_read) {
            transition(commands, {
                image_barrier(multisampled.image, VK_IMAGE_ASPECT_COLOR_BIT, attachment, attachment,
                              output, color_access, output, color_access),
                image_barrier(depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, depth_read ? read_only : attachment, attachment,
                              depth_read ? fragment : depth_stages, depth_read ? VK_ACCESS_2_NONE : depth_write,
                              depth_stages, depth_write | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT)});
            color_attachment.loadOp = depth_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            vkCmdBeginRendering(commands, &info);
        };
        if (ripples)
            transition(commands, {image_barrier(settled.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                                attachment, fragment | output, color_write, output, color_access)});
        if (clouds) aim({}, false);
        else if (ripples) aim(settled.view, false);
        vkCmdBeginRendering(commands, &info);
        if (translucent) draw_water(commands, slot, crowd_bound);
        const auto& clip = shadow_pass ? frame.light : frame.camera;
        // The marks lie on the opaque scene and under everything that blends.
        const bool solids = !effect_meshes(frame, true).empty();
        if (layer == Layer::scene && (solids || !frame.marks_drawn.empty())) {
            draw_batches(commands, Layer::backdrop, slot, frame, clip, crowd_bound);
            draw_solids(commands, frame, crowd_bound);
            draw_extras(commands, frame.marks_drawn);
            draw_batches(commands, Layer::translucent, slot, frame, clip, crowd_bound);
        } else {
            draw_batches(commands, layer, slot, frame, clip, crowd_bound);
            if (refract) {
                draw_solids(commands, frame, crowd_bound);
                draw_extras(commands, frame.marks_drawn);
            }
        }
        if (translucent) draw_glass(commands, slot, frame.ranges, crowd_bound);
        if (effects) {
            if (clouds) {
                vkCmdEndRendering(commands);
                transition(commands, {
                    image_barrier(cloud.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, attachment,
                                  fragment | output, color_write, output, color_access),
                    image_barrier(depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, attachment, read_only, depth_stages,
                                  depth_write, fragment, sampled_read)});
                record_clouds(commands, frame);
                transition(commands, {image_barrier(cloud.image, VK_IMAGE_ASPECT_COLOR_BIT, attachment, read_only,
                                                    output, color_write, fragment, sampled_read)});
                aim(ripples ? settled.view : color.view, !ripples);
                go_on(true);
                compose_clouds(commands);
            }
            draw_effects(commands, frame, history, slot.strips, crowd_bound);
            if (ripples) {
                vkCmdEndRendering(commands);
                transition(commands, {image_barrier(settled.image, VK_IMAGE_ASPECT_COLOR_BIT, attachment, read_only,
                                                    output, color_write, fragment, sampled_read)});
                aim(color.view, true);
                go_on(false);
            }
            draw_extras(commands, frame.extras_drawn);
        }
        vkCmdEndRendering(commands);
    }

    HistoryFrame plan_history(const Frame& frame) const noexcept {
        HistoryFrame result;
        const auto& key = frame.history;
        if (!has_history_materials || !key.visit || !key.camera || !key.update_ns) return result;
        result.key = key;
        if (key == last_history_key) {
            result.readable = history_readable;
            return result;
        }
        // Decide on the first image of a bank, even if it has no history runs.
        // A later image of that bank would only have its own color to copy.
        if (key.visit == last_history_key.visit && key.camera == last_history_key.camera &&
            key.update_ns > last_history_key.update_ns &&
            key.serial == static_cast<std::uint32_t>(last_history_key.serial + 1u) &&
            color_layout != VK_IMAGE_LAYOUT_UNDEFINED &&
            std::ranges::any_of(frame.particles_drawn, &ParticleRun::history)) {
            result.readable = true;
            result.report.copied = 1;
        }
        return result;
    }

    EchoFrame plan_echo(const Frame& frame) const noexcept {
        EchoFrame result{{frame.screen.blur_tick, frame.step_age}};
        if (!output_pipeline || !last_image ||
            std::ranges::all_of(screen_effects(frame), [](const auto& effect) {
                return effect.pass == mission::ScreenPass::vignette;
            })) return result;
        const bool held = echo_clock && echo_clock->tick == result.now.tick;
        const auto& source = held ? *echo_clock : *last_image;
        // Wraps with the counter. A new visit or a long pause of the renderer
        // lands outside of the range, so its first image starts without a trail.
        result.steps = static_cast<float>(static_cast<std::int32_t>(result.now.tick - source.tick)) +
                       (result.now.age - source.age);
        result.readable = result.steps >= 0.f && (held || result.steps <= max_echo_steps);
        result.steps = std::min(result.steps, max_echo_steps);
        result.copy = result.readable && !held;
        return result;
    }

    static std::span<const mission::ScreenEffect> screen_effects(const Frame& frame) noexcept {
        const auto& screen = frame.screen;
        return std::span(screen.effects).first(std::min<std::size_t>(screen.count, screen.effects.size()));
    }

    void commit(const HistoryFrame& history, const EchoFrame& echo, VkImageLayout result_layout) noexcept {
        last_history_key = history.key;
        history_readable = history.readable;
        last_history_report = history.report;
        // Without a reader the copy lapses, even one whose commands were never submitted.
        if (echo.copy) echo_clock = last_image;
        else if (!echo.readable) echo_clock.reset();
        last_image = echo.now;
        color_layout = output_pipeline ? VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL : result_layout;
    }

    // The initial frame barrier has already made the previous resolve a transfer source.
    // Nobody reads the old contents of the copies, which are replaced whole.
    void copy_previous(VkCommandBuffer commands, bool particles, bool echo) {
        constexpr auto fragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto output = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto transfer_write = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        constexpr auto color_write = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        constexpr auto read_only = VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
        constexpr auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        constexpr auto dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        VkImageCopy region{};
        region.srcSubresource = region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {width, height, 1};
        const auto copy_to = [&](VkImage image) {
            transition(commands, {image_barrier(image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, dst,
                fragment | transfer_stage, transfer_write, transfer_stage, transfer_write)});
            vkCmdCopyImage(commands, color.image, src, image, dst, 1, &region);
            transition(commands, {image_barrier(image, VK_IMAGE_ASPECT_COLOR_BIT, dst, read_only,
                transfer_stage, transfer_write, fragment, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT)});
        };
        if (particles) copy_to(history_image.image);
        if (echo) copy_to(echo_image.image);
        transition(commands, {
            image_barrier(color.image, VK_IMAGE_ASPECT_COLOR_BIT, src, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL,
                          transfer_stage | output, color_write, output,
                          VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | color_write)});
    }

    void begin_screen_pass(VkCommandBuffer commands, const Target& target, VkExtent2D extent,
                           VkAttachmentLoadOp load, VkPipeline pipeline, VkClearColorValue clear = {}) {
        auto attachment = make<VkRenderingAttachmentInfo>(VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO);
        attachment.imageView = target.view;
        attachment.imageLayout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        attachment.loadOp = load;
        attachment.clearValue.color = clear;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        auto info = make<VkRenderingInfo>(VK_STRUCTURE_TYPE_RENDERING_INFO);
        info.renderArea.extent = extent;
        info.layerCount = 1;
        info.colorAttachmentCount = 1;
        info.pColorAttachments = &attachment;
        vkCmdBeginRendering(commands, &info);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    }

    template <class Push>
    void draw_screen_pass(VkCommandBuffer commands, VkDescriptorSet set, const Push& push) {
        static_assert(sizeof(Push) <= screen_push_bytes);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, screen_pipeline_layout, 0, 1, &set, 0,
                                nullptr);
        vkCmdPushConstants(commands, screen_pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
        vkCmdDraw(commands, 3, 1, 0, 0);
    }

    // Over the resolved scene and before the bloom, where the next copy of the
    // previous image picks them up, as in the game.
    void record_effects(VkCommandBuffer commands, const Frame& frame, const EchoFrame& echo) {
        if (!output_pipeline) return;
        constexpr auto output = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto color_write = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        constexpr auto attachment = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        const double tick = frame.screen.effect_tick + double{frame.step_age};
        bool drawing = false;
        for (const auto& effect : screen_effects(frame)) {
            if (effect.pass != mission::ScreenPass::vignette && !echo.readable) continue;
            if (!drawing) {
                transition(commands, {image_barrier(color.image, VK_IMAGE_ASPECT_COLOR_BIT, attachment, attachment,
                                                    output, color_write, output,
                                                    VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | color_write)});
                begin_screen_pass(commands, color, {width, height}, VK_ATTACHMENT_LOAD_OP_LOAD, screen_pipeline);
                drawing = true;
            }
            draw_screen_pass(commands, screen_set, screen_push(effect, tick, echo.steps));
        }
        if (drawing) vkCmdEndRendering(commands);
    }

    bool focuses(const Frame& frame) const noexcept { return focus_pipeline && frame.screen.focus.on; }

    // Bloom, focus and special mode blur, from `color` to `displayed`. The latter ends
    // in ATTACHMENT_OPTIMAL, as `color` does when these passes are unavailable.
    void record_output(VkCommandBuffer commands, const Frame& frame) {
        if (!output_pipeline) return;
        constexpr auto output = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto fragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto color_write = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        constexpr auto attachment = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        const auto sample = [&](const Target& target) {
            transition(commands, {image_barrier(target.image, VK_IMAGE_ASPECT_COLOR_BIT, attachment,
                                                VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, output, color_write, fragment,
                                                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT)});
        };
        const auto draw_to = [&](const Target& target, VkExtent2D extent, VkPipeline pipeline, VkDescriptorSet set,
                                 const auto& push) {
            transition(commands, {image_barrier(target.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                                attachment, fragment | transfer_stage | output, color_write, output,
                                                color_write)});
            begin_screen_pass(commands, target, extent, VK_ATTACHMENT_LOAD_OP_DONT_CARE, pipeline);
            draw_screen_pass(commands, set, push);
            vkCmdEndRendering(commands);
        };
        const auto texel = [&](unsigned axis) {
            return 1.f / static_cast<float>(axis ? glow_extent.height : glow_extent.width);
        };
        const float threshold = frame.screen.bloom.threshold;
        // Without a range below white the slope is zero and nothing is a highlight.
        GlowPush glow_push{{texel(0), texel(1)}, threshold, threshold < 1.f ? 1.f / (1.f - threshold) : 0.f,
                           std::max(1u, (height + 2 * bloom_rows - 1) / (2 * bloom_rows))};
        sample(color);
        draw_to(glow[0], glow_extent, glow_pipeline, reduce_set, glow_push);
        sample(glow[0]);
        for (unsigned axis = 0; axis < 2; ++axis) {
            glow_push = {};
            glow_push.stride[axis] = 2.f * texel(axis);
            draw_to(glow[1 - axis], glow_extent, glow_pipeline, glow_sets[axis], glow_push);
            sample(glow[1 - axis]);
        }
        const VkExtent2D extent{width, height};
        const unsigned kind = frame.screen.blur == 9;
        auto push = output_push(frame.screen, frame.step_age);
        if (!focuses(frame)) {
            draw_to(displayed, extent, output_pipeline, output_sets[kind], push);
            return;
        }
        // The special mode blurs the focused image, so split its pass in two.
        const auto blur = std::exchange(push.blur, 0u);
        const Target& source = blur ? displayed : lit;
        const Target& focused = blur ? lit : displayed;
        draw_to(source, extent, output_pipeline, output_sets[kind], push);
        sample(source);
        if (!flares(frame))
            transition(commands, {image_barrier(depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, attachment,
                                                VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, depth_stages,
                                                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, fragment,
                                                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT)});
        draw_to(focused, extent, focus_pipeline, focus_sets[blur != 0], focus_push(frame.screen.focus, frame.camera));
        if (!blur) return;
        sample(focused);
        push.add = {};
        push.scene = 1.f;
        push.glow = {};
        push.blur = blur;
        draw_to(displayed, extent, output_pipeline, blur_sets[kind], push);
    }

    // Leaves `color` in ATTACHMENT_OPTIMAL for the following passes or the caller.
    void record_scene(VkCommandBuffer commands, FrameSlot& slot, const Frame& frame, HistoryFrame& history,
                      const EchoFrame& echo) {
        const std::array<VkBuffer, 2> buffers{geometry.handle, geometry.handle};
        const std::array<VkDeviceSize, 2> offsets{0, instance_offset};
        vkCmdBindVertexBuffers(commands, 0, 2, buffers.data(), offsets.data());
        vkCmdBindIndexBuffer(commands, geometry.handle, index_offset, VK_INDEX_TYPE_UINT32);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &slot.set, 0,
                                nullptr);

        // Old contents are discarded except when the previous resolve is the history source.
        constexpr VkAccessFlags2 depth_access =
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        constexpr VkPipelineStageFlags2 result_read = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | transfer_stage;
        constexpr auto output = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        constexpr auto color_write = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        const bool copy_particles = history.report.copied != 0;
        const bool copy_color = copy_particles || echo.copy;
        const auto color_ready = copy_color
            ? image_barrier(color.image, VK_IMAGE_ASPECT_COLOR_BIT, color_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            output | result_read, color_write, transfer_stage, VK_ACCESS_2_TRANSFER_READ_BIT)
            : image_barrier(color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL, output | result_read, color_write,
                            output, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | color_write);
        transition(commands,
                   {image_barrier(shadow.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                  VK_ACCESS_2_NONE, depth_stages, depth_access),
                    image_barrier(depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL,
                                  depth_stages | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,  // Flare and focus.
                                  VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, depth_stages, depth_access),
                    image_barrier(multisampled.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                  VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                  VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                  VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT),
                    color_ready});
        bool crowd_bound = false;  // Binding 1 persists across passes.
        render_pass(commands, Layer::shadow, slot, frame, history, crowd_bound);
        transition(commands, {image_barrier(shadow.image, VK_IMAGE_ASPECT_DEPTH_BIT,
                                            VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL,
                                            depth_stages, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT)});
        const auto visible = [&](const DrawCall& effect) {
            return effect.crowd && frame.ranges[effect.crowd - 1].count;
        };
        const bool visible_ocean = !slot.visible_water.empty();
        if (!visible_ocean && !visible(glass_draw) && !visible(ryvius_draw) &&
            std::ranges::none_of(orb_draws, visible)) {
            if (copy_color) copy_previous(commands, copy_particles, echo.copy);
            render_pass(commands, Layer::scene, slot, frame, history, crowd_bound);
            return;
        }

        // Resolve the native world before the HUD. Preserve all four color and
        // depth samples at occluder edges, and never sample the active attachment.
        constexpr auto color_access = color_write | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT;
        constexpr auto attachment = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL;
        constexpr auto fragment = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        constexpr auto sampled = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        constexpr auto read_only = VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
        if (visible_ocean) {
            transition(commands, {
                image_barrier(reflection.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, attachment,
                              fragment | output, color_write, output, color_access),
                image_barrier(reflection_depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                              attachment, depth_stages, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                              depth_stages, depth_access)});
            render_pass(commands, Layer::reflection, slot, frame, history, crowd_bound);
            transition(commands, {
                image_barrier(reflection.image, VK_IMAGE_ASPECT_COLOR_BIT, attachment, read_only,
                              output, color_write, fragment, sampled)});
        }
        transition(commands, {image_barrier(backdrop.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                            VK_IMAGE_LAYOUT_UNDEFINED, attachment,
                                            fragment | output, color_write, output, color_access)});
        render_pass(commands, Layer::backdrop, slot, frame, history, crowd_bound);
        transition(commands, {
            image_barrier(backdrop.image, VK_IMAGE_ASPECT_COLOR_BIT, attachment, read_only,
                          output, color_write, fragment, sampled),
            image_barrier(multisampled.image, VK_IMAGE_ASPECT_COLOR_BIT, attachment, attachment,
                          output, color_access, output, color_access),
            image_barrier(depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, attachment, attachment,
                          depth_stages, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, depth_stages, depth_access)});
        if (copy_color) copy_previous(commands, copy_particles, echo.copy);
        render_pass(commands, Layer::translucent, slot, frame, history, crowd_bound);
    }

    // The scene keeps its fixed internal size; the blit adapts it to the window if needed.
    void record_present(VkCommandBuffer commands, VkImage target) {
        transition(commands, {image_barrier(target, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, transfer_stage, VK_ACCESS_2_NONE,
                                            transfer_stage, VK_ACCESS_2_TRANSFER_WRITE_BIT)});
        const bool same_size = swapchain_extent.width == width && swapchain_extent.height == height;
        const VkImageBlit blit =
            whole_blit(0, corner(width, height), 0, corner(swapchain_extent.width, swapchain_extent.height));
        vkCmdBlitImage(commands, result().image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                       same_size ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        transition(commands, {image_barrier(target, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, transfer_stage,
                                            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                            VK_ACCESS_2_NONE)});
    }

    void record_capture(VkCommandBuffer commands) {
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {width, height, 1};
        vkCmdCopyImageToBuffer(commands, result().image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.handle, 1, &copy);
        auto host_ready = make<VkMemoryBarrier2>(VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
        host_ready.srcStageMask = transfer_stage;
        host_ready.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        host_ready.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        host_ready.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        memory_barrier(commands, host_ready);
    }

    // Written once all the earlier work ends, so queued images do not count twice.
    void mark(VkCommandBuffer commands, std::uint32_t index, std::uint32_t which) {
        if (timer) vkCmdWriteTimestamp2(commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, timer,
                                        timer_marks * index + which);
    }

    // The GPU no longer uses the slot, so its last times are ready. Never waits.
    void start_timer(VkCommandBuffer commands, std::uint32_t index) {
        if (!timer) return;
        auto& last = slots[index].timed_recording;
        ++recordings;
        last_gpu_time = {};
        std::array<std::uint64_t, timer_marks> at{};
        if (last && vkGetQueryPoolResults(device, timer, timer_marks * index, timer_marks, sizeof(at), at.data(),
                                          sizeof(at[0]), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            const auto span = [&](unsigned i) {
                return static_cast<std::uint64_t>(static_cast<double>((at[i + 1] - at[i]) & timer_mask) * timer_period);
            };
            last_gpu_time = {span(0), span(1), static_cast<std::uint32_t>(recordings - last)};
        }
        last = recordings;
        vkCmdResetQueryPool(commands, timer, timer_marks * index, timer_marks);
        mark(commands, index, 0);
    }

    void record(VkCommandBuffer commands, std::uint32_t index, const Frame& frame) {
        if (!borrowed) fail("record() needs a borrowed device");
        if (!commands || index >= slots.size()) fail("record() was given no command buffer or an unknown slot");
        validate_frame(frame);
        auto history = plan_history(frame);
        const auto echo = plan_echo(frame);
        write_frame(slots[index], frame);
        // Nothing throws from here on: the lender's command buffer is never left half written.
        start_timer(commands, index);
        record_scene(commands, slots[index], frame, history, echo);
        mark(commands, index, 1);
        record_flare(commands, slots[index], frame);
        record_effects(commands, frame, echo);
        record_output(commands, frame);
        mark(commands, index, 2);
        transition(commands, {image_barrier(result().image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL,
                                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT)});
        commit(history, echo, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }

    bool draw(const Frame& frame, Image* capture, Presentation* feedback, int index) {
        if (borrowed) fail("draw() is not available on a borrowed device");
        validate_frame(frame);  // Reject an invalid frame before acquiring a swapchain image.
        split_triangles = 0;
        last_history_report = {};
        const VkDeviceSize capture_size = VkDeviceSize{width} * height * 4;
        if (capture && !readback.handle) {
            create_buffer(readback, capture_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        }
        FrameSlot& slot = slots[next_slot];
        wait(slot);  // Bounds the CPU to frames_in_flight; it never waits for the frame just sent.
        std::uint32_t image = 0;
        if (surface && !acquire(slot.acquired, image)) {
            // Hidden window: skip the frame. The slot is untouched, so the next call reuses it.
            if (capture) fail("cannot capture while the window is not presenting");
            return false;
        }
        auto history = plan_history(frame);
        const auto echo = plan_echo(frame);
        write_frame(slot, frame);

        begin(slot);
        record_scene(slot.commands, slot, frame, history, echo);
        record_flare(slot.commands, slot, frame);
        record_effects(slot.commands, frame, echo);
        record_output(slot.commands, frame);
        const bool reads_color = surface || capture;
        if (reads_color) {
            transition(slot.commands,
                       {image_barrier(result().image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL,
                                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, transfer_stage,
                                      VK_ACCESS_2_TRANSFER_READ_BIT)});
        }
        if (surface) record_present(slot.commands, swapchain_images[image]);
        if (capture) record_capture(slot.commands);
        check(vkEndCommandBuffer(slot.commands), "vkEndCommandBuffer");
        submit(slot, slot.acquired, surface ? rendered[image] : VK_NULL_HANDLE);
        commit(history, echo, reads_color ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL);
        next_slot = (next_slot + 1) % frames_in_flight;
        if (surface) {
            if (feedback) feedback->before(index);
            present(image);
        }

        if (capture) {
            wait(slot);
            const auto* const pixels = static_cast<const std::uint8_t*>(readback.mapped);
            capture->width = width;
            capture->height = height;
            capture->layers = capture->depth = 1;
            capture->rgba.assign(pixels, pixels + capture_size);
            // Cutouts leave their coverage in alpha; the saved picture must be opaque.
            for (std::size_t i = 3; i < capture->rgba.size(); i += 4) capture->rgba[i] = 255;
        }
        return !surface || !swapchain_stale;
    }
};

Renderer::Renderer(SDL_Window* window, const std::filesystem::path& shaders, const Scene& scene,
                   std::uint32_t width, std::uint32_t height)
    : state_(std::make_unique<Impl>()) {
    state_->width = width;
    state_->height = height;
    state_->init(window, shaders, scene);
}

Renderer::Renderer(const BorrowedDevice& lender, const std::filesystem::path& shaders, const Scene& scene,
                   std::uint32_t width, std::uint32_t height)
    : state_(std::make_unique<Impl>()) {
    state_->width = width;
    state_->height = height;
    state_->init(lender, shaders, scene);
}

Renderer::~Renderer() = default;

bool Renderer::draw(const Frame& frame, Image* capture, Presentation* feedback, int index) {
    return state_->draw(frame, capture, feedback, index);
}

void Renderer::finish() {
    if (state_->borrowed) fail("finish() is not available on a borrowed device");
    check(state_->vkDeviceWaitIdle(state_->device), "vkDeviceWaitIdle");
}

void Renderer::record(VkCommandBuffer commands, std::uint32_t slot, const Frame& frame) {
    state_->record(commands, slot, frame);
}

VkImageView Renderer::output() const {
    if (!state_->borrowed) fail("output() needs a borrowed device");
    return state_->result().view;
}

VkExtent2D Renderer::render_extent() const noexcept { return {state_->width, state_->height}; }

HistoryReport Renderer::history_report() const noexcept { return state_->last_history_report; }

GpuTime Renderer::gpu_time() const noexcept { return state_->last_gpu_time; }

unsigned Renderer::screen_passes() const noexcept {
    return state_->focus_pipeline ? 2 : state_->output_pipeline ? 1 : 0;
}

bool Renderer::draws_extras() const noexcept { return state_->stone_pipeline; }  // The last one to be created.
bool Renderer::draws_flare() const noexcept { return state_->flare_pipeline; }
bool Renderer::draws_sparks() const noexcept { return state_->cloud_compose_pipeline; }
bool Renderer::draws_liquids() const noexcept { return state_->liquid_pipelines[1]; }

std::uint64_t Renderer::skipped_by_splits() const noexcept { return state_->split_triangles; }

std::string Renderer::device() const { return state_->description; }

}  // namespace n3::vk_scene
