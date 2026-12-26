#pragma once
#include "bridge.h"
#include "gpu_memory.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <kin/core/profile.hpp>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace kin::gpu {
inline void native_require(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}
inline void native_vkcheck(VkResult result, const char* operation) {
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string(operation) + " returned " + std::to_string(result));
}
struct NativeRayBudget {
    uint64_t limit = 32 * 1024 * 1024, used = 0, peak = 0;
    uint64_t allocations = 0, frees = 0;
};
// clang-format off
#define VK_FUNCTIONS(X) \
    X(vkCreateBuffer) \
    X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) \
    X(vkAllocateMemory) \
    X(vkFreeMemory) \
    X(vkBindBufferMemory) \
    X(vkMapMemory) \
    X(vkUnmapMemory) \
    X(vkGetBufferDeviceAddress) \
    X(vkCreateAccelerationStructureKHR) \
    X(vkDestroyAccelerationStructureKHR) \
    X(vkGetAccelerationStructureBuildSizesKHR) \
    X(vkGetAccelerationStructureDeviceAddressKHR) \
    X(vkCmdBuildAccelerationStructuresKHR) \
    X(vkCmdPipelineBarrier) \
    X(vkCmdFillBuffer) \
    X(vkCmdCopyBuffer) \
    X(vkCreateDescriptorSetLayout) \
    X(vkDestroyDescriptorSetLayout) \
    X(vkCreatePipelineLayout) \
    X(vkDestroyPipelineLayout) \
    X(vkCreateShaderModule) \
    X(vkDestroyShaderModule) \
    X(vkCreateComputePipelines) \
    X(vkDestroyPipeline) \
    X(vkCreateDescriptorPool) \
    X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) \
    X(vkUpdateDescriptorSets) \
    X(vkCmdBindPipeline) \
    X(vkCmdBindDescriptorSets) \
    X(vkCmdPushConstants) \
    X(vkCmdDispatch) \
    X(vkCreateSampler) \
    X(vkDestroySampler)
// clang-format on

// Concrete Vulkan resource set shared by the standalone proof and scene acceleration structures.
class NativeRayResources {
public:
    KinVkContext context{};
    SDL_GPUDevice* sdl;
    struct Buffer {
        VkBuffer buffer{};
        VkDeviceMemory memory{};
        VkDeviceAddress address{};
        VkDeviceSize bytes{};
    };
    std::vector<std::unique_ptr<Buffer>> buffers;
    VkPipeline pipeline{};
    VkPipelineLayout layout{};
    VkDescriptorSetLayout set_layout{};
    VkDescriptorPool pool{};
    VkShaderModule shader{};
    VkSampler sampler{};
    VkSampler linear_sampler{};
    bool probe_layout = false, probe_counts = false, probe_maps = false, reflection = false;
    VkPhysicalDeviceMemoryProperties memory{};
    VkPhysicalDeviceAccelerationStructurePropertiesKHR properties{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
    uint64_t native_bytes = 0;
    std::shared_ptr<NativeRayBudget> budget;
    VkPhysicalDeviceProperties device_properties{};
#define FIELD(name) PFN_##name name{};
    VK_FUNCTIONS(FIELD)
#undef FIELD
    NativeRayResources(SDL_GPUDevice* device, uint64_t max_bytes = 32 * 1024 * 1024,
                       std::shared_ptr<NativeRayBudget> shared_budget = {})
        : sdl(device), budget(shared_budget ? shared_budget : std::make_shared<NativeRayBudget>()) {
        KIN_PROFILE_SCOPE("ray.resources.init");
        if (!shared_budget)
            budget->limit = max_bytes;
        native_require(kin_vk_context(sdl, KIN_VK_BRIDGE_ABI, &context), "RT context");
#define LOAD(name)                                                                                                     \
    name = reinterpret_cast<PFN_##name>(context.device_proc(context.device, #name));                                   \
    native_require(name != nullptr, #name);
        VK_FUNCTIONS(LOAD)
#undef LOAD
        auto get_memory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            context.instance_proc(context.instance, "vkGetPhysicalDeviceMemoryProperties"));
        auto get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
            context.instance_proc(context.instance, "vkGetPhysicalDeviceProperties2"));
        native_require(get_memory && get_properties, "physical device queries");
        get_memory(context.physical_device, &memory);
        VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p.pNext = &properties;
        get_properties(context.physical_device, &p);
        native_require(properties.maxGeometryCount >= 1 && properties.maxPrimitiveCount >= 1 &&
                           properties.maxInstanceCount >= 1,
                       "AS limits");
        device_properties = p.properties;
    }
    ~NativeRayResources() { cleanup(); }
    NativeRayResources(const NativeRayResources&) = delete;
    void cleanup() noexcept {
        KIN_PROFILE_SCOPE("ray.resources.cleanup");
        if (pool)
            vkDestroyDescriptorPool(context.device, pool, nullptr);
        if (sampler)
            vkDestroySampler(context.device, sampler, nullptr);
        if (linear_sampler)
            vkDestroySampler(context.device, linear_sampler, nullptr);
        if (pipeline)
            vkDestroyPipeline(context.device, pipeline, nullptr);
        if (shader)
            vkDestroyShaderModule(context.device, shader, nullptr);
        if (layout)
            vkDestroyPipelineLayout(context.device, layout, nullptr);
        if (set_layout)
            vkDestroyDescriptorSetLayout(context.device, set_layout, nullptr);
        for (auto& b : buffers) {
            if (b->buffer)
                vkDestroyBuffer(context.device, b->buffer, nullptr);
            if (b->memory) {
                {
                    KIN_PROFILE_SCOPE("ray.memory.free");
                    vkFreeMemory(context.device, b->memory, nullptr);
                    ++budget->frees;
                }
                untrack_native_buffer(sdl, b.get());
                budget->used -= b->bytes;
            }
        }
        buffers.clear();
        pool = VK_NULL_HANDLE;
        sampler = VK_NULL_HANDLE;
        linear_sampler = VK_NULL_HANDLE;
        pipeline = VK_NULL_HANDLE;
        shader = VK_NULL_HANDLE;
        layout = VK_NULL_HANDLE;
        set_layout = VK_NULL_HANDLE;
        native_bytes = 0;
    }
    enum class Mapping { None, Host, PreferLocal };
    struct MemoryTypes {
        uint32_t first = VK_MAX_MEMORY_TYPES, retry = VK_MAX_MEMORY_TYPES;
    };
    static MemoryTypes memory_types(const VkPhysicalDeviceMemoryProperties& memory, const VkMemoryRequirements& needs,
                                    Mapping mapping) {
        constexpr VkMemoryPropertyFlags local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        constexpr VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        const auto required = mapping == Mapping::None ? local : host;
        MemoryTypes types;
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
            const auto& type = memory.memoryTypes[i];
            if (!(needs.memoryTypeBits & (1u << i)) || (type.propertyFlags & required) != required ||
                memory.memoryHeaps[type.heapIndex].size < needs.size)
                continue;
            if (mapping != Mapping::PreferLocal)
                return {i};
            auto& choice = (type.propertyFlags & local) ? types.first : types.retry;
            if (choice == VK_MAX_MEMORY_TYPES)
                choice = i;
        }
        return types.first == VK_MAX_MEMORY_TYPES ? MemoryTypes{types.retry} : types;
    }
    Buffer& buffer(VkDeviceSize bytes, VkBufferUsageFlags usage, const void* data = nullptr,
                   Mapping mapping = Mapping::None) {
        KIN_PROFILE_SCOPE("ray.buffer");
        auto& b = *buffers.emplace_back(std::make_unique<Buffer>());
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        ci.size = bytes;
        ci.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        native_vkcheck(vkCreateBuffer(context.device, &ci, nullptr, &b.buffer), "create native buffer");
        VkMemoryRequirements needs{};
        vkGetBufferMemoryRequirements(context.device, b.buffer, &needs);
        native_require(needs.size <= budget->limit && budget->used <= budget->limit - needs.size,
                       "native allocation budget");
        const auto types = memory_types(memory, needs, data ? Mapping::Host : mapping);
        native_require(types.first != VK_MAX_MEMORY_TYPES, "native memory type");
        VkMemoryAllocateFlagsInfo af{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
        af.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.pNext = &af;
        ai.allocationSize = needs.size;
        ai.memoryTypeIndex = types.first;
        {
            KIN_PROFILE_SCOPE("ray.memory.allocate");
            auto result = vkAllocateMemory(context.device, &ai, nullptr, &b.memory);
            if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY && types.retry != VK_MAX_MEMORY_TYPES) {
                ai.memoryTypeIndex = types.retry;
                result = vkAllocateMemory(context.device, &ai, nullptr, &b.memory);
            }
            native_vkcheck(result, "allocate native memory");
            ++budget->allocations;
        }
        b.bytes = needs.size;
        native_bytes += needs.size;
        budget->used += needs.size;
        budget->peak = std::max(budget->peak, budget->used);
        track_native_buffer(sdl, &b, needs.size);
        native_vkcheck(vkBindBufferMemory(context.device, b.buffer, b.memory, 0), "bind native memory");
        if (data) {
            KIN_PROFILE_SCOPE("ray.buffer.upload");
            void* mapped = nullptr;
            native_vkcheck(vkMapMemory(context.device, b.memory, 0, bytes, 0, &mapped), "map build inputs");
            std::memcpy(mapped, data, bytes);
            vkUnmapMemory(context.device, b.memory);
        }
        VkBufferDeviceAddressInfo address{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        address.buffer = b.buffer;
        b.address = vkGetBufferDeviceAddress(context.device, &address);
        native_require(b.address != 0, "buffer device address");
        return b;
    }
    VkDeviceAddress as_address(VkAccelerationStructureKHR as) {
        VkAccelerationStructureDeviceAddressInfoKHR i{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        i.accelerationStructure = as;
        return vkGetAccelerationStructureDeviceAddressKHR(context.device, &i);
    }
    void create_as(VkAccelerationStructureBuildGeometryInfoKHR& build, VkAccelerationStructureGeometryKHR& geometry,
                   VkAccelerationStructureTypeKHR type, VkAccelerationStructureKHR& result, uint32_t count = 1) {
        KIN_PROFILE_SCOPE("ray.as.storage");
        build.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        build.type = type;
        build.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        build.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        build.geometryCount = 1;
        build.pGeometries = &geometry;

        VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        vkGetAccelerationStructureBuildSizesKHR(context.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &build,
                                                &count, &sizes);
        auto& storage = buffer(sizes.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR);
        VkAccelerationStructureCreateInfoKHR ci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
        ci.buffer = storage.buffer;
        ci.size = sizes.accelerationStructureSize;
        ci.type = type;
        native_vkcheck(vkCreateAccelerationStructureKHR(context.device, &ci, nullptr, &result),
                       "create acceleration structure");
        build.dstAccelerationStructure = result;
        auto alignment = properties.minAccelerationStructureScratchOffsetAlignment;
        auto& scratch = buffer(sizes.buildScratchSize + alignment, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        build.scratchData.deviceAddress = (scratch.address + alignment - 1) & ~VkDeviceAddress(alignment - 1);
    }
    static std::vector<uint8_t> read_shader(const char* path) {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        native_require(bool(file), "open ray-query SPIR-V");
        auto bytes = file.tellg();
        native_require(bytes > 0 && bytes % 4 == 0, "SPIR-V size");
        std::vector<uint8_t> code(static_cast<size_t>(bytes));
        file.seekg(0);
        file.read(reinterpret_cast<char*>(code.data()), bytes);
        native_require(bool(file), "read SPIR-V");
        return code;
    }
    void init_pipeline(const char* path, bool legacy_pool = true, uint32_t push_bytes = 0) {
        init_pipeline(read_shader(path), legacy_pool, push_bytes);
    }
    void init_pipeline(std::span<const uint8_t> bytes, bool legacy_pool = true, uint32_t push_bytes = 0,
                       bool probes = false, bool counted = false, bool maps = false, bool reflections = false) {
        probe_layout = probes;
        probe_counts = counted;
        probe_maps = maps;
        reflection = reflections;
        VkDescriptorSetLayoutBinding bindings[14] = {
            {0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        if (probes) {
            const VkDescriptorType types[9] = {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
                                               VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                               VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                               VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                               VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                               VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                               VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                               VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                               VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
            for (uint32_t i = 0; i < 9; ++i)
                bindings[i] = {i, types[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        if (counted || reflection)
            bindings[9] = {9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo si{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        si.bindingCount = probes ? (counted || reflection ? 10 : 9) : 4;
        if (maps) {
            const auto& limits = device_properties.limits;
            const auto samplers = KIN_VK_PROBE_MAPS + 3u + (reflection ? KIN_VK_REFLECTION_TEXTURES : 0u);
            native_require(limits.maxPerStageDescriptorSamplers >= samplers &&
                               limits.maxPerStageDescriptorSampledImages >= samplers &&
                               limits.maxDescriptorSetSamplers >= samplers && limits.maxDescriptorSetSampledImages >= samplers &&
                               limits.maxPerStageResources >= samplers + 7, "native GI sampler budget unsupported");
            bindings[si.bindingCount++] = {10, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, KIN_VK_PROBE_MAPS,
                                           VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        if (reflection) {
            bindings[si.bindingCount++] = {11, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3,
                                           VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
            for (uint32_t slot : {12u, 13u})
                bindings[si.bindingCount++] = {slot, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                               VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        si.pBindings = bindings;
        native_vkcheck(vkCreateDescriptorSetLayout(context.device, &si, nullptr, &set_layout),
                       "create descriptor layout");
        VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        li.setLayoutCount = 1;
        li.pSetLayouts = &set_layout;
        native_require(push_bytes <= device_properties.limits.maxPushConstantsSize, "native push constant limit");
        VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, push_bytes};
        li.pushConstantRangeCount = push_bytes ? 1 : 0;
        li.pPushConstantRanges = push_bytes ? &push : nullptr;
        native_vkcheck(vkCreatePipelineLayout(context.device, &li, nullptr, &layout), "create pipeline layout");
        native_require(!bytes.empty() && bytes.size() % 4 == 0, "SPIR-V size");
        std::vector<uint32_t> code(bytes.size() / 4);
        std::memcpy(code.data(), bytes.data(), bytes.size());
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code.size() * 4;
        mi.pCode = code.data();
        native_vkcheck(vkCreateShaderModule(context.device, &mi, nullptr, &shader), "create ray-query shader");
        VkComputePipelineCreateInfo pi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pi.layout = layout;
        pi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pi.stage.module = shader;
        pi.stage.pName = "main";
        native_vkcheck(vkCreateComputePipelines(context.device, VK_NULL_HANDLE, 1, &pi, nullptr, &pipeline),
                       "create ray-query pipeline");
        if (legacy_pool)
            pool = make_pool(32);
        VkSamplerCreateInfo sampler_info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sampler_info.magFilter = sampler_info.minFilter = VK_FILTER_NEAREST;
        sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sampler_info.addressModeU = sampler_info.addressModeV = sampler_info.addressModeW =
            VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        native_vkcheck(vkCreateSampler(context.device, &sampler_info, nullptr, &sampler), "create input sampler");
        if (probes) {
            sampler_info.magFilter = sampler_info.minFilter = VK_FILTER_LINEAR;
            native_vkcheck(vkCreateSampler(context.device, &sampler_info, nullptr, &linear_sampler),
                           "create probe sampler");
        }
    }
    VkDescriptorPool make_pool(uint32_t sets = 1) {
        VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, sets},
                                        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, sets},
                                        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * sets}};
        if (probe_layout) {
            sizes[1] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, (probe_counts || reflection ? 6u : 5u) * sets};
            sizes[2] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                        (3u + (reflection ? KIN_VK_REFLECTION_TEXTURES : 0u) + (probe_maps ? KIN_VK_PROBE_MAPS : 0)) *
                            sets};
        }
        VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        info.maxSets = sets;
        info.poolSizeCount = 3;
        info.pPoolSizes = sizes;
        VkDescriptorPool result{};
        native_vkcheck(vkCreateDescriptorPool(context.device, &info, nullptr, &result),
                       "native dispatch descriptor pool");
        return result;
    }
    VkDescriptorSet allocate_set(VkDescriptorPool descriptor_pool) {
        VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        info.descriptorPool = descriptor_pool;
        info.descriptorSetCount = 1;
        info.pSetLayouts = &set_layout;
        VkDescriptorSet set{};
        native_vkcheck(vkAllocateDescriptorSets(context.device, &info, &set), "native dispatch descriptor set");
        return set;
    }
    void write_set(VkDescriptorSet set, VkAccelerationStructureKHR acceleration, const KinVkOutput& out) {
        VkWriteDescriptorSetAccelerationStructureKHR as{
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
        as.accelerationStructureCount = 1;
        as.pAccelerationStructures = &acceleration;
        VkDescriptorImageInfo image{};
        image.imageView = out.view;
        image.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkDescriptorImageInfo inputs[2] = {{sampler, out.depth_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                           {sampler, out.normals_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
        VkWriteDescriptorSet writes[4]{};
        for (auto& w : writes) {
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = set;
            w.descriptorCount = 1;
        }
        writes[0].pNext = &as;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        writes[1].dstBinding = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[1].pImageInfo = &image;
        for (unsigned i = 0; i < 2; ++i) {
            writes[i + 2].dstBinding = i + 2;
            writes[i + 2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i + 2].pImageInfo = &inputs[i];
        }
        vkUpdateDescriptorSets(context.device, 4, writes, 0, nullptr);
    }
};
#undef VK_FUNCTIONS
} // namespace kin::gpu
