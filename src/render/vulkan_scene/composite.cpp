#include "renderer.h"  // First: it includes Vulkan without prototypes.

#include "composite.h"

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

// Matches the bindings of compose.frag.
enum Binding : std::uint32_t { scene_binding, hud_binding, ramp_binding, binding_count };
constexpr std::array<VkDescriptorType, binding_count> binding_types{
    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
};

// Also the distance between slots: Vulkan never asks for an offset alignment above 256.
constexpr VkDeviceSize ramp_bytes = 256 * sizeof(std::uint32_t);

// Matches the push constant block of compose.frag.
struct Inputs {
    std::uint32_t has_hud;
    std::uint32_t has_ramp;
    std::uint32_t cinematic;
};

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error("vulkan_scene composite: " + message);
}

void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) throw VulkanError(result, operation);
}

template <class T>
T make(VkStructureType type) {
    T value{};
    value.sType = type;
    return value;
}

VkWriteDescriptorSet write_to(VkDescriptorSet target, Binding binding) {
    auto write = make<VkWriteDescriptorSet>(VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
    write.dstSet = target;
    write.dstBinding = binding;
    write.descriptorCount = 1;
    write.descriptorType = binding_types[binding];
    return write;
}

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

#define N3_VK_COMPOSITE_FUNCTIONS(X) \
    X(vkAllocateDescriptorSets)      \
    X(vkAllocateMemory)              \
    X(vkBindBufferMemory)            \
    X(vkCmdBindDescriptorSets)       \
    X(vkCmdBindPipeline)             \
    X(vkCmdDraw)                     \
    X(vkCmdPushConstants)            \
    X(vkCreateBuffer)                \
    X(vkCreateDescriptorPool)        \
    X(vkCreateDescriptorSetLayout)   \
    X(vkCreateGraphicsPipelines)     \
    X(vkCreatePipelineLayout)        \
    X(vkCreateSampler)               \
    X(vkCreateShaderModule)          \
    X(vkDestroyBuffer)               \
    X(vkDestroyDescriptorPool)       \
    X(vkDestroyDescriptorSetLayout)  \
    X(vkDestroyPipeline)             \
    X(vkDestroyPipelineLayout)       \
    X(vkDestroySampler)              \
    X(vkDestroyShaderModule)         \
    X(vkFreeMemory)                  \
    X(vkGetBufferMemoryRequirements) \
    X(vkMapMemory)                   \
    X(vkUpdateDescriptorSets)

struct Api {
#define N3_VK_DECLARE(name) PFN_##name name{};
    N3_VK_COMPOSITE_FUNCTIONS(N3_VK_DECLARE)
#undef N3_VK_DECLARE
};

}  // namespace

// The destructor releases whatever exists if the constructor throws half way.
struct Composite::Impl : Api {
    VkDevice device{};  // Borrowed. Set once every entry point is loaded.
    VkImageView output{};
    VkBuffer ramp_buffer{};  // One ramp per submission slot.
    VkDeviceMemory ramp_memory{};
    std::byte* ramps{};  // Mapped for as long as the memory exists.
    VkSampler sampler{};
    VkDescriptorSetLayout set_layout{};
    VkDescriptorPool pool{};
    std::vector<VkDescriptorSet> sets;  // One per submission slot.
    VkPipelineLayout pipeline_layout{};
    VkShaderModule vertex{}, fragment{};
    // Render passes are compatible when their format matches, so that is the key. Entries
    // stay until destruction: an earlier one may still be in flight after a format change.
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
        vkDestroyBuffer(device, ramp_buffer, nullptr);
        vkFreeMemory(device, ramp_memory, nullptr);
    }

    void init(const BorrowedDevice& lender, const std::filesystem::path& shaders, VkImageView scene) {
        if (!scene) fail("there is no native scene to show");
        output = scene;
        load(lender);
        create_ramps(lender);
        create_descriptors(lender.frame_slots);
        write_fixed_descriptors();
        create_pipeline_layout();
        vertex = load_shader(shaders / "compose.vert.spv");
        fragment = load_shader(shaders / "compose.frag.spv");
    }

    void load(const BorrowedDevice& lender) {
        if (!lender.get_instance_proc_addr || !lender.instance || !lender.physical || !lender.device ||
            lender.frame_slots == 0) {
            fail("the borrowed device is incomplete");
        }
        const auto get_device_proc_addr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
            lender.get_instance_proc_addr(lender.instance, "vkGetDeviceProcAddr"));
        if (!get_device_proc_addr) fail("vkGetDeviceProcAddr is missing");
#define N3_VK_LOAD(name)                                                              \
    name = reinterpret_cast<PFN_##name>(get_device_proc_addr(lender.device, #name));  \
    if (!name) fail(#name " is missing");
        N3_VK_COMPOSITE_FUNCTIONS(N3_VK_LOAD)
#undef N3_VK_LOAD
        device = lender.device;
    }

    void create_ramps(const BorrowedDevice& lender) {
        auto info = make<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        info.size = ramp_bytes * lender.frame_slots;
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(vkCreateBuffer(device, &info, nullptr, &ramp_buffer), "vkCreateBuffer");

        VkMemoryRequirements needs{};
        vkGetBufferMemoryRequirements(device, ramp_buffer, &needs);
        auto allocation = make<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        allocation.allocationSize = needs.size;
        allocation.memoryTypeIndex = coherent_memory_type(lender, needs.memoryTypeBits);
        check(vkAllocateMemory(device, &allocation, nullptr, &ramp_memory), "vkAllocateMemory");
        check(vkBindBufferMemory(device, ramp_buffer, ramp_memory, 0), "vkBindBufferMemory");
        void* mapped{};
        check(vkMapMemory(device, ramp_memory, 0, VK_WHOLE_SIZE, 0, &mapped), "vkMapMemory");
        ramps = static_cast<std::byte*>(mapped);
    }

    static std::uint32_t coherent_memory_type(const BorrowedDevice& lender, std::uint32_t allowed) {
        const auto get_memory_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            lender.get_instance_proc_addr(lender.instance, "vkGetPhysicalDeviceMemoryProperties"));
        if (!get_memory_properties) fail("vkGetPhysicalDeviceMemoryProperties is missing");
        VkPhysicalDeviceMemoryProperties memory{};
        get_memory_properties(lender.physical, &memory);
        constexpr VkMemoryPropertyFlags wanted =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (std::uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
            if ((allowed >> i & 1u) && (memory.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
        }
        fail("there is no host visible and coherent memory for the ramp");
    }

    void create_descriptors(std::uint32_t slot_count) {
        auto sampling = make<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
        sampling.magFilter = sampling.minFilter = VK_FILTER_LINEAR;
        sampling.addressModeU = sampling.addressModeV = sampling.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampling.maxAnisotropy = 1.0f;
        check(vkCreateSampler(device, &sampling, nullptr, &sampler), "vkCreateSampler");

        std::array<VkDescriptorSetLayoutBinding, binding_count> bindings{};
        std::array<VkDescriptorPoolSize, binding_count> sizes{};
        for (std::uint32_t i = 0; i < binding_count; ++i) {
            bindings[i].binding = i;
            bindings[i].descriptorType = binding_types[i];
            bindings[i].descriptorCount = 1;
            bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            sizes[i] = {binding_types[i], slot_count};
        }
        auto layout = make<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
        layout.bindingCount = binding_count;
        layout.pBindings = bindings.data();
        check(vkCreateDescriptorSetLayout(device, &layout, nullptr, &set_layout), "vkCreateDescriptorSetLayout");

        auto pool_info = make<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        pool_info.maxSets = slot_count;
        pool_info.poolSizeCount = binding_count;
        pool_info.pPoolSizes = sizes.data();
        check(vkCreateDescriptorPool(device, &pool_info, nullptr, &pool), "vkCreateDescriptorPool");

        const std::vector<VkDescriptorSetLayout> layouts(slot_count, set_layout);
        sets.resize(slot_count);
        auto allocation = make<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
        allocation.descriptorPool = pool;
        allocation.descriptorSetCount = slot_count;
        allocation.pSetLayouts = layouts.data();
        check(vkAllocateDescriptorSets(device, &allocation, sets.data()), "vkAllocateDescriptorSets");
    }

    // The scene and each slot's ramp range never change. Only the HUD does, in prepare().
    void write_fixed_descriptors() {
        const VkDescriptorImageInfo scene{sampler, output, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        for (std::size_t slot = 0; slot < sets.size(); ++slot) {
            const VkDescriptorBufferInfo ramp{ramp_buffer, slot * ramp_bytes, ramp_bytes};
            std::array writes{write_to(sets[slot], scene_binding), write_to(sets[slot], ramp_binding)};
            writes[0].pImageInfo = &scene;
            writes[1].pBufferInfo = &ramp;
            vkUpdateDescriptorSets(device, static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
        }
    }

    void create_pipeline_layout() {
        const VkPushConstantRange range{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Inputs)};
        auto info = make<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
        info.setLayoutCount = 1;
        info.pSetLayouts = &set_layout;
        info.pushConstantRangeCount = 1;
        info.pPushConstantRanges = &range;
        check(vkCreatePipelineLayout(device, &info, nullptr, &pipeline_layout), "vkCreatePipelineLayout");
    }

    VkShaderModule load_shader(const std::filesystem::path& path) {
        const std::vector<std::uint32_t> words = read_spirv(path);
        auto info = make<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        info.codeSize = words.size() * sizeof(std::uint32_t);
        info.pCode = words.data();
        VkShaderModule module{};
        check(vkCreateShaderModule(device, &info, nullptr, &module), "vkCreateShaderModule");
        return module;
    }

    VkPipeline pipeline_for(VkRenderPass pass, VkFormat format) {
        for (const auto& entry : pipelines) {
            if (entry.first == format) return entry.second;
        }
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

        // The owner sets both on the command buffer.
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
        info.subpass = 0;
        return vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &created);
    }

    void prepare(std::uint32_t slot, VkRenderPass pass, VkFormat format, VkImageView hud, const std::uint32_t* gamma, bool cinematic) {
        ready = false;
        if (slot >= sets.size()) fail("unknown submission slot " + std::to_string(slot));
        if (!pass || format == VK_FORMAT_UNDEFINED) fail("the render pass or its format is missing");
        pipeline = pipeline_for(pass, format);
        set = sets[slot];
        inputs = {hud ? 1u : 0u, gamma ? 1u : 0u, cinematic ? 1u : 0u};
        if (gamma) std::memcpy(ramps + slot * ramp_bytes, gamma, ramp_bytes);

        // Always rewritten: a new view may reuse the handle of a destroyed one. Without a HUD
        // the shader does not read this binding, but it must still be valid.
        const VkDescriptorImageInfo image{sampler, hud ? hud : output, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        auto write = write_to(set, hud_binding);
        write.pImageInfo = &image;
        vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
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

Composite::Composite(const BorrowedDevice& lender, const std::filesystem::path& shaders, VkImageView output)
    : state_(std::make_unique<Impl>()) {
    state_->init(lender, shaders, output);
}

Composite::~Composite() = default;

void Composite::prepare(std::uint32_t slot, VkRenderPass pass, VkFormat format, VkImageView hud,
                        const std::uint32_t* gamma, bool cinematic) {
    state_->prepare(slot, pass, format, hud, gamma, cinematic);
}

void Composite::compose(VkCommandBuffer commands) noexcept { state_->compose(commands); }

}  // namespace n3::vk_scene
