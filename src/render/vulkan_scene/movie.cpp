#include "movie.h"  // First: it includes Vulkan without prototypes.

#include <array>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace n3::vk_scene {
namespace {

// Matches the bindings of movie.frag.
enum Binding : std::uint32_t { luma_binding, cr_binding, cb_binding, hud_binding, ramp_binding, binding_count };
constexpr std::uint32_t plane_count = 3;
constexpr VkDeviceSize ramp_bytes = 256 * sizeof(std::uint32_t);

// Matches the push constant block of movie.frag.
struct Inputs {
    std::array<float, 4> rect;
    std::array<float, 12> matrix;
    std::uint32_t has_hud;
    std::uint32_t has_ramp;
};

void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) throw VulkanError(result, operation);
}

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error("vulkan_scene movie: " + message);
}

template <class T>
T make(VkStructureType type) {
    T value{};
    value.sType = type;
    return value;
}

std::vector<std::uint32_t> read_spirv(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) fail("cannot open shader " + path.string());
    const std::streamoff size = file.tellg();
    if (size < 20 || size % 4 != 0) fail("invalid SPIR-V size in " + path.string());
    std::vector<std::uint32_t> words(static_cast<std::size_t>(size) / 4);
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(words.data()), size)) fail("cannot read shader " + path.string());
    return words;
}

#define N3_VK_MOVIE_FUNCTIONS(X)        \
    X(vkAllocateDescriptorSets)         \
    X(vkAllocateMemory)                 \
    X(vkBindBufferMemory)               \
    X(vkBindImageMemory)                \
    X(vkCmdBindDescriptorSets)          \
    X(vkCmdBindPipeline)                \
    X(vkCmdCopyBufferToImage)           \
    X(vkCmdDraw)                        \
    X(vkCmdPipelineBarrier)             \
    X(vkCmdPushConstants)               \
    X(vkCreateBuffer)                   \
    X(vkCreateDescriptorPool)           \
    X(vkCreateDescriptorSetLayout)      \
    X(vkCreateGraphicsPipelines)        \
    X(vkCreateImage)                    \
    X(vkCreateImageView)                \
    X(vkCreatePipelineLayout)           \
    X(vkCreateSampler)                  \
    X(vkCreateShaderModule)             \
    X(vkDestroyBuffer)                  \
    X(vkDestroyDescriptorPool)          \
    X(vkDestroyDescriptorSetLayout)     \
    X(vkDestroyImage)                   \
    X(vkDestroyImageView)               \
    X(vkDestroyPipeline)                \
    X(vkDestroyPipelineLayout)          \
    X(vkDestroySampler)                 \
    X(vkDestroyShaderModule)            \
    X(vkFreeMemory)                     \
    X(vkGetBufferMemoryRequirements)    \
    X(vkGetImageMemoryRequirements)     \
    X(vkMapMemory)                      \
    X(vkUpdateDescriptorSets)

struct Api {
#define N3_VK_DECLARE(name) PFN_##name name{};
    N3_VK_MOVIE_FUNCTIONS(N3_VK_DECLARE)
#undef N3_VK_DECLARE
};

struct Buffer {
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    std::byte* bytes{};  // Mapped for as long as the memory exists.
    VkDeviceSize size{};
};

struct Plane {
    VkImage image{};
    VkDeviceMemory memory{};
    VkImageView view{};
    movie::Extent extent{};
};

// One submission slot: nothing here is touched while the GPU may use it.
struct Slot {
    Buffer staging;
    std::array<Plane, plane_count> planes;
    VkDescriptorSet set{};
    std::uint64_t serial{};  // Of the picture the planes hold, zero for none.
};

}  // namespace

// The destructor releases whatever exists if the constructor throws half way.
struct MovieDraw::Impl : Api {
    VkDevice device{};  // Borrowed. Set once every entry point is loaded.
    VkPhysicalDeviceMemoryProperties memory{};
    Buffer ramps;  // One ramp per submission slot.
    VkSampler sampler{};
    VkDescriptorSetLayout set_layout{};
    VkDescriptorPool pool{};
    std::vector<Slot> slots;
    VkPipelineLayout pipeline_layout{};
    VkShaderModule vertex{}, fragment{};
    // By format, as in Composite: an earlier one may still be in flight.
    std::vector<std::pair<VkFormat, VkPipeline>> pipelines;

    // Written by prepare() and consumed by compose().
    bool ready{};
    VkPipeline pipeline{};
    VkDescriptorSet set{};
    Inputs inputs{};

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    ~Impl() {
        if (!device) return;
        for (const auto& entry : pipelines) vkDestroyPipeline(device, entry.second, nullptr);
        vkDestroyShaderModule(device, vertex, nullptr);
        vkDestroyShaderModule(device, fragment, nullptr);
        vkDestroyPipelineLayout(device, pipeline_layout, nullptr);
        vkDestroyDescriptorPool(device, pool, nullptr);
        vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
        vkDestroySampler(device, sampler, nullptr);
        for (auto& slot : slots) {
            release(slot.staging);
            for (auto& plane : slot.planes) release(plane);
        }
        release(ramps);
    }

    void release(Buffer& buffer) noexcept {
        vkDestroyBuffer(device, buffer.buffer, nullptr);
        vkFreeMemory(device, buffer.memory, nullptr);
        buffer = {};
    }

    void release(Plane& plane) noexcept {
        vkDestroyImageView(device, plane.view, nullptr);
        vkDestroyImage(device, plane.image, nullptr);
        vkFreeMemory(device, plane.memory, nullptr);
        plane = {};
    }

    std::uint32_t memory_type(std::uint32_t allowed, VkMemoryPropertyFlags wanted) const {
        for (std::uint32_t i = 0; i < memory.memoryTypeCount; ++i)
            if ((allowed >> i & 1u) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
        fail("there is no suitable memory type");
    }

    VkDeviceMemory allocate(const VkMemoryRequirements& needs, VkMemoryPropertyFlags wanted) {
        auto info = make<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        info.allocationSize = needs.size;
        info.memoryTypeIndex = memory_type(needs.memoryTypeBits, wanted);
        VkDeviceMemory allocated{};
        check(vkAllocateMemory(device, &info, nullptr, &allocated), "vkAllocateMemory");
        return allocated;
    }

    void create_buffer(Buffer& made, VkDeviceSize size, VkBufferUsageFlags usage) {
        auto info = make<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        info.size = size;
        info.usage = usage;
        check(vkCreateBuffer(device, &info, nullptr, &made.buffer), "vkCreateBuffer");
        VkMemoryRequirements needs{};
        vkGetBufferMemoryRequirements(device, made.buffer, &needs);
        made.memory = allocate(needs, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        check(vkBindBufferMemory(device, made.buffer, made.memory, 0), "vkBindBufferMemory");
        void* mapped{};
        check(vkMapMemory(device, made.memory, 0, VK_WHOLE_SIZE, 0, &mapped), "vkMapMemory");
        made.bytes = static_cast<std::byte*>(mapped);
        made.size = size;
    }

    void create_plane(Plane& made, movie::Extent extent) {
        auto info = make<VkImageCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = VK_FORMAT_R8_UNORM;
        info.extent = {extent.width, extent.height, 1};
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        check(vkCreateImage(device, &info, nullptr, &made.image), "vkCreateImage");
        VkMemoryRequirements needs{};
        vkGetImageMemoryRequirements(device, made.image, &needs);
        made.memory = allocate(needs, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        check(vkBindImageMemory(device, made.image, made.memory, 0), "vkBindImageMemory");
        auto view = make<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        view.image = made.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = VK_FORMAT_R8_UNORM;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(vkCreateImageView(device, &view, nullptr, &made.view), "vkCreateImageView");
        made.extent = extent;
    }

    void init(const BorrowedDevice& lender, const std::filesystem::path& shaders) {
        load(lender);
        slots.resize(lender.frame_slots);
        create_buffer(ramps, ramp_bytes * lender.frame_slots, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        create_descriptors();
        const VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Inputs)};
        auto info = make<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        info.setLayoutCount = 1;
        info.pSetLayouts = &set_layout;
        info.pushConstantRangeCount = 1;
        info.pPushConstantRanges = &range;
        check(vkCreatePipelineLayout(device, &info, nullptr, &pipeline_layout), "vkCreatePipelineLayout");
        vertex = load_shader(shaders / "compose.vert.spv");
        fragment = load_shader(shaders / "movie.frag.spv");
    }

    void load(const BorrowedDevice& lender) {
        if (!lender.get_instance_proc_addr || !lender.instance || !lender.physical || !lender.device ||
            !lender.frame_slots)
            fail("the borrowed device is incomplete");
        const auto get_device_proc_addr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
            lender.get_instance_proc_addr(lender.instance, "vkGetDeviceProcAddr"));
        const auto get_memory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            lender.get_instance_proc_addr(lender.instance, "vkGetPhysicalDeviceMemoryProperties"));
        if (!get_device_proc_addr || !get_memory) fail("the instance functions are missing");
        get_memory(lender.physical, &memory);
#define N3_VK_LOAD(name)                                                             \
    name = reinterpret_cast<PFN_##name>(get_device_proc_addr(lender.device, #name)); \
    if (!name) fail(#name " is missing");
        N3_VK_MOVIE_FUNCTIONS(N3_VK_LOAD)
#undef N3_VK_LOAD
        device = lender.device;
    }

    static VkDescriptorType type_of(std::uint32_t binding) {
        return binding == ramp_binding ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                                       : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    }

    void create_descriptors() {
        auto sampling = make<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
        sampling.magFilter = sampling.minFilter = VK_FILTER_LINEAR;
        sampling.addressModeU = sampling.addressModeV = sampling.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampling.maxAnisotropy = 1.0f;
        check(vkCreateSampler(device, &sampling, nullptr, &sampler), "vkCreateSampler");

        const auto count = static_cast<std::uint32_t>(slots.size());
        std::array<VkDescriptorSetLayoutBinding, binding_count> bindings{};
        std::array<VkDescriptorPoolSize, binding_count> sizes{};
        for (std::uint32_t i = 0; i < binding_count; ++i) {
            bindings[i] = {i, type_of(i), 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
            sizes[i] = {type_of(i), count};
        }
        auto layout = make<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        layout.bindingCount = binding_count;
        layout.pBindings = bindings.data();
        check(vkCreateDescriptorSetLayout(device, &layout, nullptr, &set_layout), "vkCreateDescriptorSetLayout");
        auto pool_info = make<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        pool_info.maxSets = count;
        pool_info.poolSizeCount = binding_count;
        pool_info.pPoolSizes = sizes.data();
        check(vkCreateDescriptorPool(device, &pool_info, nullptr, &pool), "vkCreateDescriptorPool");
        for (auto& slot : slots) {
            auto allocation = make<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
            allocation.descriptorPool = pool;
            allocation.descriptorSetCount = 1;
            allocation.pSetLayouts = &set_layout;
            check(vkAllocateDescriptorSets(device, &allocation, &slot.set), "vkAllocateDescriptorSets");
        }
    }

    VkShaderModule load_shader(const std::filesystem::path& path) {
        const auto words = read_spirv(path);
        auto info = make<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        info.codeSize = words.size() * sizeof(std::uint32_t);
        info.pCode = words.data();
        VkShaderModule module{};
        check(vkCreateShaderModule(device, &info, nullptr, &module), "vkCreateShaderModule");
        return module;
    }

    VkPipeline pipeline_for(VkRenderPass pass, VkFormat format) {
        for (const auto& entry : pipelines)
            if (entry.first == format) return entry.second;
        pipelines.emplace_back(format, VK_NULL_HANDLE);  // Owned before it exists, so it cannot leak.
        const VkResult result = create_pipeline(pass, pipelines.back().second);
        if (result != VK_SUCCESS) {
            pipelines.pop_back();
            check(result, "vkCreateGraphicsPipelines");
        }
        return pipelines.back().second;
    }

    VkResult create_pipeline(VkRenderPass pass, VkPipeline& created) {
        std::array<VkPipelineShaderStageCreateInfo, 2> stages;
        stages.fill(make<VkPipelineShaderStageCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO));
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vertex;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fragment;
        stages[0].pName = stages[1].pName = "main";

        const auto input =
            make<VkPipelineVertexInputStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        auto assembly =
            make<VkPipelineInputAssemblyStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        const std::array dynamic_states{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        auto dynamic = make<VkPipelineDynamicStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
        dynamic.dynamicStateCount = static_cast<std::uint32_t>(dynamic_states.size());
        dynamic.pDynamicStates = dynamic_states.data();
        auto view = make<VkPipelineViewportStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
        view.viewportCount = 1;
        view.scissorCount = 1;
        auto raster =
            make<VkPipelineRasterizationStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_NONE;
        raster.lineWidth = 1.0f;
        auto samples =
            make<VkPipelineMultisampleStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
        samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState attachment{};  // Opaque: no blending.
        attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                    VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        auto blend =
            make<VkPipelineColorBlendStateCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
        blend.attachmentCount = 1;
        blend.pAttachments = &attachment;

        auto info = make<VkGraphicsPipelineCreateInfo>(VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
        info.stageCount = static_cast<std::uint32_t>(stages.size());
        info.pStages = stages.data();
        info.pVertexInputState = &input;
        info.pInputAssemblyState = &assembly;
        info.pViewportState = &view;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &samples;
        info.pColorBlendState = &blend;
        info.pDynamicState = &dynamic;
        info.layout = pipeline_layout;
        info.renderPass = pass;
        return vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &created);
    }

    void move(VkCommandBuffer commands, const Slot& slot, VkImageLayout from, VkImageLayout to,
              VkPipelineStageFlags before, VkAccessFlags written, VkPipelineStageFlags after, VkAccessFlags read) {
        std::array<VkImageMemoryBarrier, plane_count> barriers{};
        for (std::uint32_t i = 0; i < plane_count; ++i) {
            barriers[i] = make<VkImageMemoryBarrier>(VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
            barriers[i].srcAccessMask = written;
            barriers[i].dstAccessMask = read;
            barriers[i].oldLayout = from;
            barriers[i].newLayout = to;
            barriers[i].srcQueueFamilyIndex = barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barriers[i].image = slot.planes[i].image;
            barriers[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        vkCmdPipelineBarrier(commands, before, after, 0, 0, nullptr, 0, nullptr, plane_count, barriers.data());
    }

    void upload(VkCommandBuffer commands, Slot& slot, const movie::Picture& picture) {
        const std::array extents{picture.luma, picture.chroma, picture.chroma};
        std::size_t needed = 0;
        for (const auto e : extents) needed += std::size_t{e.width} * e.height;
        if (!needed || picture.planes.size() != needed) fail("the picture is incomplete");

        // The GPU has finished with the slot, so what it holds may be replaced.
        if (slot.staging.size < needed) {
            release(slot.staging);
            create_buffer(slot.staging, needed, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        }
        for (std::uint32_t i = 0; i < plane_count; ++i) {
            auto& plane = slot.planes[i];
            if (plane.view && plane.extent.width == extents[i].width && plane.extent.height == extents[i].height)
                continue;
            release(plane);
            create_plane(plane, extents[i]);
        }
        std::memcpy(slot.staging.bytes, picture.planes.data(), needed);

        move(commands, slot, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkDeviceSize offset = 0;
        for (std::uint32_t i = 0; i < plane_count; ++i) {
            VkBufferImageCopy copy{};
            copy.bufferOffset = offset;
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {extents[i].width, extents[i].height, 1};
            vkCmdCopyBufferToImage(commands, slot.staging.buffer, slot.planes[i].image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            offset += VkDeviceSize{extents[i].width} * extents[i].height;
        }
        move(commands, slot, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
             VK_ACCESS_SHADER_READ_BIT);
    }

    void prepare(std::uint32_t index, VkCommandBuffer commands, VkRenderPass pass, VkFormat format,
                 VkImageView hud, const std::uint32_t* gamma, const movie::Picture& picture) {
        ready = false;
        if (index >= slots.size()) fail("unknown submission slot " + std::to_string(index));
        if (!pass || format == VK_FORMAT_UNDEFINED) fail("the render pass or its format is missing");
        pipeline = pipeline_for(pass, format);
        auto& slot = slots[index];
        if (slot.serial != picture.serial) {
            slot.serial = 0;
            upload(commands, slot, picture);
            slot.serial = picture.serial;
        }
        set = slot.set;
        inputs = {picture.rect, picture.matrix, hud ? 1u : 0u, gamma ? 1u : 0u};
        if (gamma) std::memcpy(ramps.bytes + index * ramp_bytes, gamma, ramp_bytes);

        // Without a HUD the shader does not read its binding, but it must still be valid.
        std::array<VkDescriptorImageInfo, ramp_binding> images{};
        for (std::uint32_t i = 0; i < plane_count; ++i) images[i].imageView = slot.planes[i].view;
        images[hud_binding].imageView = hud ? hud : slot.planes[0].view;
        std::array<VkWriteDescriptorSet, binding_count> writes{};
        const VkDescriptorBufferInfo ramp{ramps.buffer, index * ramp_bytes, ramp_bytes};
        for (std::uint32_t i = 0; i < binding_count; ++i) {
            writes[i] = make<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = type_of(i);
            if (i == ramp_binding) {
                writes[i].pBufferInfo = &ramp;
            } else {
                images[i].sampler = sampler;
                images[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                writes[i].pImageInfo = &images[i];
            }
        }
        vkUpdateDescriptorSets(device, binding_count, writes.data(), 0, nullptr);
        ready = true;
    }

    void compose(VkCommandBuffer commands) noexcept {
        if (!ready) return;
        ready = false;
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(commands, pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(inputs), &inputs);
        vkCmdDraw(commands, 3, 1, 0, 0);
    }
};

MovieDraw::MovieDraw(const BorrowedDevice& lender, const std::filesystem::path& shaders)
    : state_(std::make_unique<Impl>()) {
    state_->init(lender, shaders);
}

MovieDraw::~MovieDraw() = default;

void MovieDraw::prepare(std::uint32_t slot, VkCommandBuffer commands, VkRenderPass pass, VkFormat format,
                        VkImageView hud, const std::uint32_t* gamma, const movie::Picture& picture) {
    state_->prepare(slot, commands, pass, format, hud, gamma, picture);
}

void MovieDraw::compose(VkCommandBuffer commands) noexcept { state_->compose(commands); }

}  // namespace n3::vk_scene
