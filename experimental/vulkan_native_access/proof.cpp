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
    X(vkCmdDispatch)
// clang-format on

// A deliberately bounded native owner. PendingSubmission retains it until a real SDL fence completes.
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
    void cleanup() {
        if (pool)
            vkDestroyDescriptorPool(context.device, pool, nullptr);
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
        VkDescriptorSetLayoutBinding bindings[2] = {
            {0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo si{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        si.bindingCount = 2;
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
                                        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 32}};
        VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool_info.maxSets = 32;
        pool_info.poolSizeCount = 2;
        pool_info.pPoolSizes = sizes;
        vkcheck(vkCreateDescriptorPool(context.device, &pool_info, nullptr, &pool), "create descriptor pool");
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
        VkWriteDescriptorSet writes[2]{};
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
        vkUpdateDescriptorSets(context.device, 2, writes, 0, nullptr);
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

struct PendingSubmission {
    SDL_GPUDevice* device;
    SDL_GPUFence* fence;
    std::shared_ptr<Triangle> owner;
    PendingSubmission(SDL_GPUDevice* d, SDL_GPUFence* f, std::shared_ptr<Triangle> o)
        : device(d), fence(f), owner(std::move(o)) {
        require(fence, "submission fence");
    }
    ~PendingSubmission() {
        if (fence) {
            SDL_WaitForGPUFences(device, true, &fence, 1);
            SDL_ReleaseGPUFence(device, fence);
        }
    }
    PendingSubmission(const PendingSubmission&) = delete;
};

void check_image(GpuDevice& device, const GpuTexture& texture, unsigned size) {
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
            bool expected = edge > 0;
            auto i = (y * size + x) * 4;
            require(pixels[i + (expected ? 0 : 2)] > 250 && pixels[i + (expected ? 2 : 0)] < 5 && pixels[i + 3] > 250,
                    "analytic hit/miss image");
            (expected ? hit : miss)++;
        }
    require(hit > 0 && miss > 0, "both hit and miss coverage");
}

int run(bool required) {
    App app{{.mode = AppMode::Windowed}};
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
    std::deque<std::unique_ptr<PendingSubmission>> pending;
    auto state = std::make_shared<Triangle>(device.handle());
    auto native_bytes = state->native_bytes;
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
    const auto start = std::chrono::steady_clock::now();
    for (unsigned frame = 0; frame < 8; ++frame) {
        if (frame % 2 == 0) {
            unsigned size = frame % 4 == 0 ? 64 : 96;
            output = device.create_target(size, size, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                          SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
            composed = device.create_render_texture(size, size, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
        }
        auto size = output.width();
        auto commands = device.begin_frame();
        require(kin_vk_record(device.handle(), commands.command_buffer(), output.handle(), true, Triangle::callback,
                              state.get()),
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
        pending.emplace_back(std::make_unique<PendingSubmission>(device.handle(), commands.submit_with_fence(), state));
        if (pending.size() > 2)
            pending.pop_front();
        if (frame % 2 == 1)
            check_image(device, composed, size);
    }
    state.reset();
    pending.clear();
    require(gpu_memory_stats(device.handle()).buffer_bytes == baseline, "native retirement returns ledger to baseline");
    // Cancellation after native recording: command buffer dies before native resources.
    {
        auto canceled = std::make_shared<Triangle>(device.handle());
        {
            auto commands = device.begin_frame();
            require(kin_vk_record(device.handle(), commands.command_buffer(), output.handle(), true, Triangle::callback,
                                  canceled.get()),
                    "cancelable native record");
        }
    }
    require(gpu_memory_stats(device.handle()).buffer_bytes == baseline, "canceled native ledger baseline");
    {
        auto failed = std::make_shared<Triangle>(device.handle());
        auto fail_after_record = [](const KinVkContext* context, const KinVkOutput* output, void* user) -> bool {
            Triangle::callback(context, output, user);
            return false;
        };
        {
            auto commands = device.begin_frame();
            require(!kin_vk_record(device.handle(), commands.command_buffer(), output.handle(), true, fail_after_record,
                                   failed.get()),
                    "partial recording failure");
        }
    }
    require(gpu_memory_stats(device.handle()).buffer_bytes == baseline, "failed recording ledger baseline");
    // Descriptor validation must reject before invoking the recorder.
    {
        auto wrong = device.create_render_texture(32, 32);
        auto commands = device.begin_frame();
        require(!kin_vk_record(device.handle(), commands.command_buffer(), wrong.handle(), true, Triangle::callback,
                               nullptr),
                "non-storage output rejection");
    }
    {
        auto commands = device.begin_frame();
        auto* pass = SDL_BeginGPUCopyPass(commands.command_buffer());
        require(pass != nullptr, "begin active copy pass");
        require(!kin_vk_record(device.handle(), commands.command_buffer(), output.handle(), true, Triangle::callback,
                               nullptr),
                "active pass rejection");
        SDL_EndGPUCopyPass(pass);
    }
    auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::cout << "PASS frames=8 resize_checks=4 native_bytes=" << native_bytes << " elapsed_ms=" << elapsed
              << " (includes test readback; not GPU throughput)\n";
    return 0;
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
        return run(required);
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
