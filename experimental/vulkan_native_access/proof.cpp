#include "bridge.h"
#include "gpu_device.hpp"
#include "gpu_geometry_batch.hpp"
#include "gpu_memory.hpp"
#include "gpu_pipeline_cache.hpp"
#include "gpu_shader.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <kin/platform/app.hpp>
#include <kin/platform/window.hpp>
#include <memory>
#include <stdexcept>
#include <vector>

using namespace kin;
using namespace kin::gpu;
namespace {
void require(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(std::string(message) + ": " + SDL_GetError());
}
void vkcheck(VkResult result, const char* operation) {
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string(operation) + " returned " + std::to_string(result));
}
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
    X(vkCmdDispatch) \
    X(vkCreateSampler) \
    X(vkDestroySampler)
// clang-format on

// A bounded native payload. GpuFrame and GpuDevice retain its ownership token through completion.
class Triangle {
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
    VkAccelerationStructureKHR blas{}, tlas{};
    VkAccelerationStructureBuildGeometryInfoKHR blas_build{}, tlas_build{};
    VkAccelerationStructureGeometryKHR triangles{}, instances{};
    VkPipeline pipeline{};
    VkPipelineLayout layout{};
    VkDescriptorSetLayout set_layout{};
    VkDescriptorPool pool{};
    VkShaderModule shader{};
    VkSampler sampler{};
    VkPhysicalDeviceMemoryProperties memory{};
    VkPhysicalDeviceAccelerationStructurePropertiesKHR properties{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
    bool built = false;
    unsigned recorded = 0;
    uint64_t native_bytes = 0;
    uint64_t budget;
    std::string failure;
#define FIELD(name) PFN_##name name{};
    VK_FUNCTIONS(FIELD)
#undef FIELD
    explicit Triangle(SDL_GPUDevice* device, uint64_t max_bytes = 32 * 1024 * 1024) : sdl(device), budget(max_bytes) {
        require(kin_vk_context(sdl, KIN_VK_BRIDGE_ABI, &context), "RT context");
#define LOAD(name)                                                                                                     \
    name = reinterpret_cast<PFN_##name>(context.device_proc(context.device, #name));                                   \
    require(name != nullptr, #name);
        VK_FUNCTIONS(LOAD)
#undef LOAD
        try {
            init();
        } catch (...) {
            cleanup();
            throw;
        }
    }
    ~Triangle() { cleanup(); }
    Triangle(const Triangle&) = delete;
    void cleanup() noexcept {
        if (pool)
            vkDestroyDescriptorPool(context.device, pool, nullptr);
        if (sampler)
            vkDestroySampler(context.device, sampler, nullptr);
        if (pipeline)
            vkDestroyPipeline(context.device, pipeline, nullptr);
        if (shader)
            vkDestroyShaderModule(context.device, shader, nullptr);
        if (layout)
            vkDestroyPipelineLayout(context.device, layout, nullptr);
        if (set_layout)
            vkDestroyDescriptorSetLayout(context.device, set_layout, nullptr);
        if (tlas)
            vkDestroyAccelerationStructureKHR(context.device, tlas, nullptr);
        if (blas)
            vkDestroyAccelerationStructureKHR(context.device, blas, nullptr);
        for (auto& b : buffers) {
            if (b->buffer)
                vkDestroyBuffer(context.device, b->buffer, nullptr);
            if (b->memory) {
                vkFreeMemory(context.device, b->memory, nullptr);
                untrack_native_buffer(sdl, b.get());
            }
        }
        buffers.clear();
        pool = VK_NULL_HANDLE;
        sampler = VK_NULL_HANDLE;
        pipeline = VK_NULL_HANDLE;
        shader = VK_NULL_HANDLE;
        layout = VK_NULL_HANDLE;
        set_layout = VK_NULL_HANDLE;
        tlas = blas = VK_NULL_HANDLE;
        native_bytes = 0;
    }
    Buffer& buffer(VkDeviceSize bytes, VkBufferUsageFlags usage, const void* data = nullptr) {
        auto& b = *buffers.emplace_back(std::make_unique<Buffer>());
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        ci.size = bytes;
        ci.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        vkcheck(vkCreateBuffer(context.device, &ci, nullptr, &b.buffer), "create native buffer");
        VkMemoryRequirements needs{};
        vkGetBufferMemoryRequirements(context.device, b.buffer, &needs);
        require(needs.size <= budget && native_bytes <= budget - needs.size, "native allocation budget");
        auto flags = data ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                          : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        uint32_t type = memory.memoryTypeCount;
        for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
            if ((needs.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & flags) == flags) {
                type = i;
                break;
            }
        require(type < memory.memoryTypeCount, "native memory type");
        VkMemoryAllocateFlagsInfo af{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
        af.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.pNext = &af;
        ai.allocationSize = needs.size;
        ai.memoryTypeIndex = type;
        vkcheck(vkAllocateMemory(context.device, &ai, nullptr, &b.memory), "allocate native memory");
        b.bytes = needs.size;
        native_bytes += needs.size;
        track_native_buffer(sdl, &b, needs.size);
        vkcheck(vkBindBufferMemory(context.device, b.buffer, b.memory, 0), "bind native memory");
        if (data) {
            void* mapped = nullptr;
            vkcheck(vkMapMemory(context.device, b.memory, 0, bytes, 0, &mapped), "map build inputs");
            std::memcpy(mapped, data, bytes);
            vkUnmapMemory(context.device, b.memory);
        }
        VkBufferDeviceAddressInfo address{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        address.buffer = b.buffer;
        b.address = vkGetBufferDeviceAddress(context.device, &address);
        require(b.address != 0, "buffer device address");
        return b;
    }
    VkDeviceAddress as_address(VkAccelerationStructureKHR as) {
        VkAccelerationStructureDeviceAddressInfoKHR i{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        i.accelerationStructure = as;
        return vkGetAccelerationStructureDeviceAddressKHR(context.device, &i);
    }
    void create_as(VkAccelerationStructureBuildGeometryInfoKHR& build, VkAccelerationStructureGeometryKHR& geometry,
                   VkAccelerationStructureTypeKHR type, VkAccelerationStructureKHR& result) {
        build.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        build.type = type;
        build.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        build.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        build.geometryCount = 1;
        build.pGeometries = &geometry;
        uint32_t count = 1;
        VkAccelerationStructureBuildSizesInfoKHR sizes{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        vkGetAccelerationStructureBuildSizesKHR(context.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &build,
                                                &count, &sizes);
        auto& storage = buffer(sizes.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR);
        VkAccelerationStructureCreateInfoKHR ci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
        ci.buffer = storage.buffer;
        ci.size = sizes.accelerationStructureSize;
        ci.type = type;
        vkcheck(vkCreateAccelerationStructureKHR(context.device, &ci, nullptr, &result),
                "create acceleration structure");
        build.dstAccelerationStructure = result;
        auto alignment = properties.minAccelerationStructureScratchOffsetAlignment;
        auto& scratch = buffer(sizes.buildScratchSize + alignment, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        build.scratchData.deviceAddress = (scratch.address + alignment - 1) & ~VkDeviceAddress(alignment - 1);
    }
    void init() {
        auto get_memory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            context.instance_proc(context.instance, "vkGetPhysicalDeviceMemoryProperties"));
        auto get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
            context.instance_proc(context.instance, "vkGetPhysicalDeviceProperties2"));
        require(get_memory && get_properties, "physical device queries");
        get_memory(context.physical_device, &memory);
        VkPhysicalDeviceProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p.pNext = &properties;
        get_properties(context.physical_device, &p);
        require(properties.maxGeometryCount >= 1 && properties.maxPrimitiveCount >= 1 &&
                    properties.maxInstanceCount >= 1,
                "AS limits");
        std::cout << "device=" << p.properties.deviceName << " type=" << p.properties.deviceType << '\n';
        const float vertices[] = {-.75f, -.75f, 0, .75f, -.75f, 0, 0, .75f, 0};
        auto& vb =
            buffer(sizeof(vertices), VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, vertices);
        triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        triangles.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        triangles.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        auto& tri = triangles.geometry.triangles;
        tri.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
        tri.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        tri.vertexData.deviceAddress = vb.address;
        tri.vertexStride = 12;
        tri.maxVertex = 2;
        tri.indexType = VK_INDEX_TYPE_NONE_KHR;
        create_as(blas_build, triangles, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, blas);
        VkAccelerationStructureInstanceKHR instance{};
        instance.transform.matrix[0][0] = instance.transform.matrix[1][1] = instance.transform.matrix[2][2] = 1;
        instance.mask = 255;
        instance.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        instance.accelerationStructureReference = as_address(blas);
        auto& ib =
            buffer(sizeof(instance), VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, &instance);
        instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        instances.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        instances.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        instances.geometry.instances.data.deviceAddress = ib.address;
        create_as(tlas_build, instances, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, tlas);
        VkDescriptorSetLayoutBinding bindings[4] = {
            {0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo si{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        si.bindingCount = 4;
        si.pBindings = bindings;
        vkcheck(vkCreateDescriptorSetLayout(context.device, &si, nullptr, &set_layout), "create descriptor layout");
        VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        li.setLayoutCount = 1;
        li.pSetLayouts = &set_layout;
        vkcheck(vkCreatePipelineLayout(context.device, &li, nullptr, &layout), "create pipeline layout");
        std::ifstream file(KIN_VK_SHADER, std::ios::binary | std::ios::ate);
        require(bool(file), "open ray-query SPIR-V");
        auto bytes = file.tellg();
        require(bytes > 0 && bytes % 4 == 0, "SPIR-V size");
        std::vector<uint32_t> code(static_cast<size_t>(bytes) / 4);
        file.seekg(0);
        file.read(reinterpret_cast<char*>(code.data()), bytes);
        require(bool(file), "read SPIR-V");
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code.size() * 4;
        mi.pCode = code.data();
        vkcheck(vkCreateShaderModule(context.device, &mi, nullptr, &shader), "create ray-query shader");
        VkComputePipelineCreateInfo pi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pi.layout = layout;
        pi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pi.stage.module = shader;
        pi.stage.pName = "main";
        vkcheck(vkCreateComputePipelines(context.device, VK_NULL_HANDLE, 1, &pi, nullptr, &pipeline),
                "create ray-query pipeline");
        VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 32},
                                        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 32},
                                        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 64}};
        VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool_info.maxSets = 32;
        pool_info.poolSizeCount = 3;
        pool_info.pPoolSizes = sizes;
        vkcheck(vkCreateDescriptorPool(context.device, &pool_info, nullptr, &pool), "create descriptor pool");
        VkSamplerCreateInfo sampler_info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sampler_info.magFilter = sampler_info.minFilter = VK_FILTER_NEAREST;
        sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sampler_info.addressModeU = sampler_info.addressModeV = sampler_info.addressModeW =
            VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        vkcheck(vkCreateSampler(context.device, &sampler_info, nullptr, &sampler), "create input sampler");
    }
    void record(const KinVkOutput& out) {
        require(recorded < 32, "bounded descriptor budget");
        VkDescriptorSet set{};
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &set_layout;
        vkcheck(vkAllocateDescriptorSets(context.device, &ai, &set), "allocate immutable submission descriptors");
        ++recorded;
        VkWriteDescriptorSetAccelerationStructureKHR as{
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
        as.accelerationStructureCount = 1;
        as.pAccelerationStructures = &tlas;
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
        if (!built) {
            VkAccelerationStructureBuildRangeInfoKHR range{};
            range.primitiveCount = 1;
            const auto* ranges = &range;
            vkCmdBuildAccelerationStructuresKHR(out.commands, 1, &blas_build, &ranges);
            VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
            barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
            vkCmdPipelineBarrier(out.commands, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                 VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 0, 1, &barrier, 0, nullptr, 0,
                                 nullptr);
            vkCmdBuildAccelerationStructuresKHR(out.commands, 1, &tlas_build, &ranges);
            vkCmdPipelineBarrier(out.commands, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
            built = true;
        }
        vkCmdBindPipeline(out.commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(out.commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
        vkCmdDispatch(out.commands, (out.width + 7) / 8, (out.height + 7) / 8, 1);
    }
    static bool callback(const KinVkContext*, const KinVkOutput* output, void* user) noexcept {
        auto& self = *static_cast<Triangle*>(user);
        try {
            self.record(*output);
            return true;
        } catch (const std::exception& e) {
            self.failure = e.what();
            return false;
        }
    }
};

void render_inputs(GpuFrame& commands, const GpuTexture& depth, const GpuTexture& normals, unsigned mode) {
    // Render reverse-Z depth and signed octahedral world normals without CPU uploads.
    SDL_GPUColorTargetInfo color{};
    color.texture = normals.handle();
    color.load_op = SDL_GPU_LOADOP_CLEAR;
    color.store_op = SDL_GPU_STOREOP_STORE;
    color.clear_color = {mode == 2 ? -1.f : 0.f, 0, 0, 0};
    color.cycle = true;
    SDL_GPUDepthStencilTargetInfo z{};
    z.texture = depth.handle();
    z.clear_depth = mode == 1 ? 0.f : .5f;
    z.load_op = SDL_GPU_LOADOP_CLEAR;
    z.store_op = SDL_GPU_STOREOP_STORE;
    z.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
    z.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    z.cycle = true;
    auto* geometry = SDL_BeginGPURenderPass(commands.command_buffer(), &color, 1, &z);
    require(geometry, "render native depth/normal inputs");
    SDL_EndGPURenderPass(geometry);
}

void check_image(GpuDevice& device, const GpuTexture& texture, unsigned size, bool receiver) {
    std::vector<u8> pixels;
    require(device.read_texture_rgba(texture, pixels), "read composited pixels");
    unsigned hit = 0, miss = 0;
    for (unsigned y = 0; y < size; ++y)
        for (unsigned x = 0; x < size; ++x) {
            float px = (x + .5f) / size * 2 - 1, py = (y + .5f) / size * 2 - 1;
            // Exclude a narrow edge band from the analytic reference, independent of traversal rounding.
            float edge = std::min({py + .75f, .75f - py, (.75f - py) * .5f - std::abs(px)});
            if (std::abs(edge) < .025f)
                continue;
            bool expected = receiver && edge > 0;
            auto i = (y * size + x) * 4;
            require(pixels[i + (expected ? 0 : 2)] > 250 && pixels[i + (expected ? 2 : 0)] < 5 && pixels[i + 3] > 250,
                    "analytic hit/miss image");
            (expected ? hit : miss)++;
        }
    require(miss > 0 && (!receiver || hit > 0), "receiver/background and normal coverage");
}

int run(bool required, App& app) {
    auto& window = app.create_window({.title = "Kin native Vulkan proof", .width = 96, .height = 96, .hidden = true});
    // Optional initialization failure is injected through an unsupported extension, not a fake capability bit.
    auto* fallback = kin_vk_create_device(true, true, "VK_KIN_nonexistent_test_extension");
    require(fallback, "baseline fallback device");
    KinVkContext absent{};
    require(!kin_vk_context(fallback, KIN_VK_BRIDGE_ABI, &absent), "failed RT request must not advertise capability");
    SDL_DestroyGPUDevice(fallback);
    GpuDevice device(window, GpuDeviceOptions{.debug = true, .native_ray_query = true});
    KinVkContext native{};
    if (!kin_vk_context(device.handle(), KIN_VK_BRIDGE_ABI, &native)) {
        if (required)
            throw std::runtime_error("required ray-query device unavailable");
        std::cout << "SKIP: baseline fallback passed; optional RT unavailable\n";
        return 77;
    }
    require(!kin_vk_context(device.handle(), KIN_VK_BRIDGE_ABI + 1, &absent), "ABI mismatch rejection");
    auto vertex = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "textured_quad.vert.spv", 1);
    auto fragment = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "textured_quad.frag.spv", 0, 1);
    GpuPipelineCache cache;
    cache.init(device.handle());
    SDL_GPUSamplerCreateInfo si{};
    si.min_filter = si.mag_filter = SDL_GPU_FILTER_NEAREST;
    si.address_mode_u = si.address_mode_v = si.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    auto* sampler = SDL_CreateGPUSampler(device.handle(), &si);
    require(sampler, "sample output sampler");
    struct SamplerCleanup {
        SDL_GPUDevice* d;
        SDL_GPUSampler* s;
        ~SamplerCleanup() { SDL_ReleaseGPUSampler(d, s); }
    } sampler_cleanup{device.handle(), sampler};
    const auto baseline = gpu_memory_stats(device.handle()).buffer_bytes;

    auto state = std::make_shared<Triangle>(device.handle());
    auto native_bytes = state->native_bytes;
    auto release = [](void* p) noexcept { static_cast<Triangle*>(p)->cleanup(); };
    auto owner = device.own_native(state, release);
    require(gpu_memory_stats(device.handle()).buffer_bytes >= baseline + native_bytes, "native allocations in ledger");
    {
        bool refused = false;
        try {
            Triangle over_budget(device.handle(), 1);
        } catch (const std::exception&) {
            refused = true;
        }
        require(refused, "native allocation budget refusal");
        require(gpu_memory_stats(device.handle()).buffer_bytes >= baseline + native_bytes,
                "failed construction preserves active native allocation ledger");
    }
    GpuTexture output;
    GpuTexture composed;
    GpuTexture depth, normals;
    const auto start = std::chrono::steady_clock::now();
    for (unsigned frame = 0; frame < 8; ++frame) {
        if (frame % 2 == 0) {
            unsigned size = frame % 4 == 0 ? 64 : 96;
            output = device.create_target(size, size, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                          SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
            composed = device.create_render_texture(size, size, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
            depth = device.create_target(size, size, SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
            normals = device.create_target(size, size, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT,
                                           SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        }
        auto size = output.width();
        auto commands = device.begin_frame();
        const unsigned mode = frame / 2 % 3;
        render_inputs(commands, depth, normals, mode);
        require(commands.record_native(output, depth, normals, owner, Triangle::callback),
                state->failure.empty() ? "native record" : state->failure.c_str());
        // Real Kin 2D batch: sample the RT output using the stock shader/pipeline path.
        GpuGeometryBatch batch;
        batch.begin(composed, {0, 0, 0, 1}, true);
        const float n = static_cast<float>(size);
        std::array<GpuVertex, 4> quad{{{0, 0, 0, 0}, {n, 0, 1, 0}, {n, n, 1, 1}, {0, n, 0, 1}}};
        batch.push_quad(quad, output.handle(), {0, 0, int(size), int(size)}, GpuBlendMode::Replace, sampler);
        GpuGeometryBatch::FlushContext ctx{};
        ctx.vertex_shader = vertex.handle();
        ctx.default_fragment = fragment.handle();
        ctx.white_texture = output.handle();
        ctx.sampler = sampler;
        ctx.target_format = composed.format();
        ctx.view.scale[0] = ctx.view.scale[1] = 2.f / n;
        batch.flush(commands, device, cache, ctx);
        if (frame % 2) {
            auto* fence = commands.submit_with_fence();
            SDL_ReleaseGPUFence(device.handle(), fence); // Caller release must not release backend retention.
            check_image(device, composed, size, mode == 0);
        } else
            commands.submit();
    }
    state.reset();
    owner.reset();
    device.wait_idle();
    require(gpu_memory_stats(device.handle()).buffer_bytes == baseline, "native retirement returns ledger to baseline");
    // Cancellation after native recording: command buffer dies before native resources.
    {
        auto canceled = std::make_shared<Triangle>(device.handle());
        auto canceled_owner = device.own_native(canceled, release);
        {
            auto commands = device.begin_frame();
            require(commands.record_native(output, depth, normals, canceled_owner, Triangle::callback),
                    "cancelable native record");
            canceled_owner.reset();
            canceled.reset();
        }
    }
    require(gpu_memory_stats(device.handle()).buffer_bytes == baseline, "canceled native ledger baseline");
    {
        auto failed = std::make_shared<Triangle>(device.handle());
        auto failed_owner = device.own_native(failed, release);
        auto fail_after_record = [](const KinVkContext* context, const KinVkOutput* output, void* user) -> bool {
            Triangle::callback(context, output, user);
            return false;
        };
        {
            auto commands = device.begin_frame();
            require(!commands.record_native(output, depth, normals, failed_owner, fail_after_record),
                    "partial recording failure");
            bool refused = false;
            try {
                commands.submit();
            } catch (const std::exception&) {
                refused = true;
            }
            require(refused, "failed native frame cannot submit");
            require(!commands.acquire_swapchain(), "failed native frame must remain cancelable");
            failed_owner.reset();
            failed.reset();
        }
    }
    require(gpu_memory_stats(device.handle()).buffer_bytes == baseline, "failed recording ledger baseline");
    // Descriptor validation must reject before invoking the recorder.
    {
        auto wrong = device.create_render_texture(32, 32);
        auto commands = device.begin_frame();
        require(!kin_vk_record(device.handle(), commands.command_buffer(), wrong.handle(), depth.handle(),
                               normals.handle(), true, Triangle::callback, nullptr),
                "non-storage output rejection");
    }
    {
        auto commands = device.begin_frame();
        auto* pass = SDL_BeginGPUCopyPass(commands.command_buffer());
        require(pass != nullptr, "begin active copy pass");
        require(!kin_vk_record(device.handle(), commands.command_buffer(), output.handle(), depth.handle(),
                               normals.handle(), true, Triangle::callback, nullptr),
                "active pass rejection");
        SDL_EndGPUCopyPass(pass);
    }
    {
        auto payload = std::make_shared<Triangle>(device.handle());
        auto token = device.own_native(payload, release);
        std::weak_ptr<NativeGpuResource> retained = token;
        auto commands = device.begin_frame();
        {
            auto transient_output =
                device.create_target(32, 32, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                     SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
            auto transient_depth =
                device.create_target(32, 32, SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
                                     SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET);
            auto transient_normals =
                device.create_target(32, 32, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT,
                                     SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
            render_inputs(commands, transient_depth, transient_normals, 0);
            require(
                commands.record_native(transient_output, transient_depth, transient_normals, token, Triangle::callback),
                "retained native record");
        } // SDL backing references must survive release of all three texture wrappers before submission.
        token.reset();
        payload.reset();
        require(!retained.expired(), "frame retains caller-released native resource");
        auto moved = std::move(commands);
        moved.submit();
        require(!retained.expired(), "device retains submitted native resource");
        device.wait_idle();
        require(retained.expired(), "native owner retires after completion");
    }
    {
        auto payload = std::make_shared<Triangle>(device.handle());
        auto token = device.own_native(payload, release);
        auto commands = device.begin_frame();
        auto wrong_size = device.create_target(17, 17, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT,
                                               SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        require(!commands.record_native(output, depth, wrong_size, token, Triangle::callback),
                "mismatched normal extent rejection");
        require(!commands.record_native(output, output, normals, token, Triangle::callback),
                "input/output alias rejection");
        require(!commands.record_native(output, GpuTexture{}, normals, token, Triangle::callback),
                "missing input rejection");
        require(payload->recorded == 0, "invalid native inputs rejected before callback");
        // Rejection does not poison an otherwise usable frame.
        require(commands.record_native(output, depth, normals, token, Triangle::callback),
                "valid record after admission rejection");
        commands.submit();
    }
    device.wait_idle();
    auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::cout << "PASS frames=8 resize_checks=4 native_bytes=" << native_bytes << " elapsed_ms=" << elapsed
              << " (includes test readback; not GPU throughput)\n";
    return 0;
}
void check_device_teardown(App& app) {
    auto& window = app.create_window({.title = "native teardown", .width = 32, .height = 32, .hidden = true});
    std::shared_ptr<Triangle> payload;
    std::shared_ptr<NativeGpuResource> token;
    {
        GpuDevice device(window, GpuDeviceOptions{.debug = true, .native_ray_query = true});
        payload = std::make_shared<Triangle>(device.handle());
        token = device.own_native(payload, [](void* p) noexcept { static_cast<Triangle*>(p)->cleanup(); });
        auto output = device.create_target(32, 32, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                           SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        auto depth = device.create_target(32, 32, SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
                                          SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET);
        auto normals = device.create_target(32, 32, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT,
                                            SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
        {
            auto frame = device.begin_frame();
            render_inputs(frame, depth, normals, 0);
            require(frame.record_native(output, depth, normals, token, Triangle::callback), "teardown native record");
            frame.submit();
        }
        auto moved = std::move(device); // Pending native owners and fences move with the real device.
    }
    require(token->get() == nullptr && payload->native_bytes == 0,
            "device teardown closes externally retained native owners");
    std::cout << "PASS backend lifetime and device teardown\n";
}
} // namespace
int main(int argc, char** argv) {
    const char* require_env = std::getenv("KIN_REQUIRE_GPU_TESTS");
    const bool required = (argc > 1 && std::string(argv[1]) == "--require-rt") ||
                          (require_env && *require_env && std::strcmp(require_env, "0") != 0);
    const char* replacement = std::getenv("SDL_DYNAMIC_API");
    if (replacement && *replacement) {
        std::cerr << "FAIL: SDL_DYNAMIC_API replacement is incompatible with the native bridge\n";
        return 1;
    }
    try {
        App app{{.mode = AppMode::Windowed}};
        const int result = run(required, app);
        if (result == 0)
            check_device_teardown(app);
        return result;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
