#include "bridge.h"
#include "gpu_device.hpp"
#include "gpu_geometry_batch.hpp"
#include "gpu_memory.hpp"
#include "gpu_native_ray_resources.hpp"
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

#ifdef KIN_EXPERIMENTAL_3D
void check_native_scene(kin::App&, bool fast_build = false);
void check_native_shadow(kin::App&);
void check_native_stock(kin::App&, bool);
void check_native_probes(kin::App&);
void check_native_adaptive_probes(kin::App&);
int run_probe_room(kin::App&, int, char**);
#endif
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
// A bounded native payload. GpuFrame and GpuDevice retain its ownership token through completion.
class Triangle : public NativeRayResources {
public:
    VkAccelerationStructureKHR blas{}, tlas{};
    VkAccelerationStructureBuildGeometryInfoKHR blas_build{}, tlas_build{};
    VkAccelerationStructureGeometryKHR triangles{}, instances{};
    bool built = false;
    unsigned recorded = 0;
    std::string failure;
    explicit Triangle(SDL_GPUDevice* device, uint64_t max_bytes = 32 * 1024 * 1024)
        : NativeRayResources(device, max_bytes) {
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
        if (tlas)
            vkDestroyAccelerationStructureKHR(context.device, tlas, nullptr);
        if (blas)
            vkDestroyAccelerationStructureKHR(context.device, blas, nullptr);
        tlas = blas = VK_NULL_HANDLE;
        NativeRayResources::cleanup();
    }
    void init() {
        std::cout << "device=" << device_properties.deviceName << " type=" << device_properties.deviceType << '\n';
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
        init_pipeline(KIN_VK_SHADER);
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
        write_set(set, tlas, out);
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

void check_memory_types() {
    using Mapping = NativeRayResources::Mapping;
    constexpr VkMemoryPropertyFlags local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    constexpr VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkPhysicalDeviceMemoryProperties memory{};
    memory.memoryHeapCount = 2;
    memory.memoryHeaps[0].size = memory.memoryHeaps[1].size = 4096;
    memory.memoryTypeCount = 4;
    memory.memoryTypes[0] = {local, 0};
    memory.memoryTypes[1] = {host, 1};
    memory.memoryTypes[2] = {local | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0}; // noncoherent
    memory.memoryTypes[3] = {local | host, 0};
    VkMemoryRequirements needs{2048, 256, 0xf};
    const auto pick = [&](Mapping mapping) { return NativeRayResources::memory_types(memory, needs, mapping); };
    require(pick(Mapping::None).first == 0 && pick(Mapping::Host).first == 1, "AS storage and upload memory");
    auto types = pick(Mapping::PreferLocal);
    require(types.first == 3 && types.retry == 1, "coherent local probe data with system memory retry");
    needs.memoryTypeBits = 0x7;
    types = pick(Mapping::PreferLocal);
    require(types.first == 1 && types.retry == VK_MAX_MEMORY_TYPES, "unavailable local mapping");
    needs.memoryTypeBits = 0xf;
    memory.memoryHeaps[0].size = 1024;
    require(pick(Mapping::PreferLocal).first == 1, "undersized local heap");
    needs.memoryTypeBits = 0xd;
    require(pick(Mapping::PreferLocal).first == VK_MAX_MEMORY_TYPES, "no compatible mapping");
}

int run(bool required, App& app) {
    check_memory_types();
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
#ifdef KIN_EXPERIMENTAL_3D
        if (argc > 1 && std::string_view(argv[1]) == "--gi-room")
            return run_probe_room(app, argc, argv);
        if (argc > 1 && std::string_view(argv[1]) == "--benchmark-stock") {
            check_native_stock(app, true);
            return 0;
        }
#endif
        const int result = run(required, app);
        if (result == 0)
            check_device_teardown(app);
#ifdef KIN_EXPERIMENTAL_3D
        if (result == 0) {
            check_native_scene(app);
            check_native_scene(app, true);
            check_native_shadow(app);
            check_native_probes(app);
            check_native_adaptive_probes(app);
            check_native_stock(app, false);
        }
#endif
        return result;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
