// Raw GI update/resolve checks use controlled fields so beauty shading cannot hide errors.
#include "../engine/src/renderer/gpu/gpu_device.hpp"
#include "gi_test_shaders.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <kin/platform/app.hpp>
#include <kin/render3d/camera3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/backend.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

using namespace kin;
namespace {
bool gpu_ready = false;
void need(bool value, const std::string& message) {
    if (!value)
        throw std::runtime_error(message);
}
void complete(SDL_GPUDevice* device, SDL_GPUCommandBuffer* cmd) {
    auto* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
    need(fence && SDL_WaitForGPUFences(device, true, &fence, 1), "GPU submission/fence failed");
    SDL_ReleaseGPUFence(device, fence);
}
struct Probes {
    float counts[4]{}, bias[4]{}, level[4][4]{}, centre[4]{};
};
struct Params {
    float to_world[16]{}, unproject_xy[4]{}, unproject_zw[4]{}, sizes[4]{}, eye[4]{}, forward[4]{};
    Probes probes;
    std::array<Vec4f, 2> emission_scale{};
    float previous[16]{}, previous_eye[4]{}, previous_forward[4]{};
};
static_assert(sizeof(Params) == 384);
float half(u16 v) {
    const int e = (v >> 10) & 31;
    if (e == 31)
        return std::numeric_limits<float>::infinity();
    return std::ldexp(e ? 1.f + (v & 1023) / 1024.f : (v & 1023) / 1024.f, e ? e - 15 : -14) *
           ((v & 0x8000) ? -1.f : 1.f);
}

// Dispatch the production update kernel with synthetic ray answers, independently of either gather backend.
struct UpdateFixture {
    struct Uniforms {
        Probes probes;
        u32 batch[4]{0, 1, 16, 0};
        Mat4f rotation = Mat4f::identity();
        float misc[4]{0, 2, 0, 0}; // hysteresis, maximum distance in probe spacings
        float light_history[4]{1, 1, 1, 1};
        float emission_history[4]{1, 1, 1, 1};
        u32 adaptive[4]{};
    } params;
    static_assert(sizeof(Uniforms) == 256);
    gpu::GpuDevice& device;
    SDL_GPUComputePipeline* pipeline = nullptr;
    std::array<gpu::GpuTexture, 3> textures;
    gpu::GpuBuffer list;
    std::vector<Vec4f> rays;
    std::vector<float> irradiance, moments, data;
    bool adaptive;

    explicit UpdateFixture(gpu::GpuDevice& dev, bool scheduled = false, bool split = false, bool groups = false)
        : device(dev), adaptive(scheduled) {
        constexpr auto use = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE |
                             SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_SIMULTANEOUS_READ_WRITE;
        textures[0] = dev.create_volume(split ? 16 : 8, groups ? 16 : 8, 1,
                                        SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, use);
        textures[1] = dev.create_volume(16, 16, 1, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, use);
        textures[2] = dev.create_volume(1, 1, 1, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, use);
        const u32 index = 0;
        list = dev.create_buffer(SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ, &index, sizeof(index));
        params.probes.counts[0] = params.probes.counts[1] = params.probes.counts[2] = 1;
        params.probes.bias[3] = params.probes.level[0][3] = 1;
        const auto code = gi_test_shaders(adaptive ? "gi_probe_update_adaptive.comp.spv" : "gi_probe_update.comp.spv");
        SDL_GPUComputePipelineCreateInfo info{};
        info.code = code.data();
        info.code_size = code.size();
        info.entrypoint = "main";
        info.format = SDL_GPU_SHADERFORMAT_SPIRV;
        info.num_readonly_storage_buffers = adaptive ? 1 : 2;
        info.num_readwrite_storage_buffers = adaptive ? 1 : 0;
        info.num_readwrite_storage_textures = 3;
        info.num_uniform_buffers = 1;
        info.threadcount_x = info.threadcount_y = 16;
        info.threadcount_z = 1;
        pipeline = SDL_CreateGPUComputePipeline(dev.handle(), &info);
        need(pipeline, "update pipeline unavailable");
    }
    ~UpdateFixture() { SDL_ReleaseGPUComputePipeline(device.handle(), pipeline); }
    void seed(int texture, int side, std::span<const u16> value) {
        const u32 width = textures[texture].width();
        std::vector<u16> pixels(width * side * value.size());
        for (size_t i = 0; i < pixels.size(); i += value.size())
            std::copy(value.begin(), value.end(), pixels.begin() + i);
        SDL_GPUTransferBufferCreateInfo info{.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
                                             .size = u32(pixels.size() * sizeof(u16))};
        auto* transfer = SDL_CreateGPUTransferBuffer(device.handle(), &info);
        need(transfer, "update seed transfer unavailable");
        auto* mapped = SDL_MapGPUTransferBuffer(device.handle(), transfer, false);
        need(mapped, "update seed mapping unavailable");
        std::memcpy(mapped, pixels.data(), info.size);
        SDL_UnmapGPUTransferBuffer(device.handle(), transfer);
        auto* cmd = SDL_AcquireGPUCommandBuffer(device.handle());
        need(cmd, "update seed command unavailable");
        auto* copy = SDL_BeginGPUCopyPass(cmd);
        need(copy, "update seed copy unavailable");
        SDL_GPUTextureTransferInfo source{.transfer_buffer = transfer};
        SDL_GPUTextureRegion target{.texture = textures[texture].handle(), .w = width, .h = u32(side), .d = 1};
        SDL_UploadToGPUTexture(copy, &source, &target, false);
        SDL_EndGPUCopyPass(copy);
        complete(device.handle(), cmd);
        SDL_ReleaseGPUTransferBuffer(device.handle(), transfer);
    }
    void reset(std::array<u16, 4> history = {}, u16 state = 0x3c00) {
        seed(0, textures[0].height(), history);
        seed(1, 16, std::array<u16, 2>{0x3800, 0x3400}); // mean .5, second moment .25
        seed(2, 1, std::array<u16, 4>{0, 0, 0, state});
    }
    void run() {
        auto answers = device.create_buffer(SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ |
                                                (adaptive ? SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE : 0),
                                            rays.data(), u32(rays.size() * sizeof(Vec4f)));
        device.flush_uploads();
        auto* cmd = SDL_AcquireGPUCommandBuffer(device.handle());
        need(cmd, "update command unavailable");
        const std::array<SDL_GPUStorageTextureReadWriteBinding, 3> targets{
            {{.texture = textures[0].handle()}, {.texture = textures[1].handle()}, {.texture = textures[2].handle()}}};
        const SDL_GPUStorageBufferReadWriteBinding state{.buffer = answers.handle(), .cycle = false};
        auto* pass = SDL_BeginGPUComputePass(cmd, targets.data(), 3, adaptive ? &state : nullptr, adaptive ? 1 : 0);
        need(pass, "update pass unavailable");
        const std::array<SDL_GPUBuffer*, 2> buffers{adaptive ? list.handle() : answers.handle(), list.handle()};
        if (!adaptive && !params.batch[3])
            params.batch[2] = u32(rays.size());
        SDL_BindGPUComputePipeline(pass, pipeline);
        SDL_BindGPUComputeStorageBuffers(pass, 0, buffers.data(), adaptive ? 1 : 2);
        SDL_PushGPUComputeUniformData(cmd, 0, &params, adaptive ? sizeof(params) : offsetof(Uniforms, adaptive));
        SDL_DispatchGPUCompute(pass, 1, 1, 1);
        SDL_EndGPUComputePass(pass);
        complete(device.handle(), cmd);
        if (adaptive) {
            std::vector<u8> bytes;
            need(device.read_buffer(answers.handle(), 0, u32(rays.size() * 16), bytes), "adaptive state readback");
            std::memcpy(rays.data(), bytes.data(), bytes.size());
        }
        std::array<std::vector<float>*, 3> outputs{&irradiance, &moments, &data};
        for (int i = 0; i < 3; ++i) {
            std::vector<u8> bytes;
            need(device.read_volume(textures[i], 1, i == 1 ? 4 : 8, bytes), "update readback failed");
            auto& values = *outputs[i];
            values.resize(bytes.size() / 2);
            for (size_t j = 0; j < values.size(); ++j) {
                u16 bits;
                std::memcpy(&bits, bytes.data() + j * 2, 2);
                values[j] = half(bits);
                need(std::isfinite(values[j]), "nonfinite update output");
            }
        }
    }
    float texel(int x, int y, int c = 0) const { return irradiance[(y * textures[0].width() + x) * 4 + c]; }
};

void update_contracts(Window& window) {
    gpu::GpuDevice device(window);
    gpu_ready = true;
    UpdateFixture f(device);
    const auto near = [](float actual, float expected, const std::string& name) {
        need(std::abs(actual - expected) <= .002f * std::max(1.f, std::abs(expected)),
             name + ": expected " + std::to_string(expected) + ", got " + std::to_string(actual));
    };
    const auto constant = [&](Vec4f expected) {
        const std::array<float, 4> channels{expected.x, expected.y, expected.z, expected.w};
        for (size_t i = 0; i < f.irradiance.size(); ++i)
            near(f.irradiance[i], channels[i % 4], "constant field including borders");
    };
    // A rotation maps Fibonacci +Z onto the actual atlas direction of interior texel (3,3).
    const Vec3f normal = normalize(Vec3f{-1, -1, 4});
    const Vec3f right = normalize(cross(Vec3f{0, 1, 0}, normal)), up = cross(normal, right);
    const std::array<Vec3f, 3> axes{right, up, normal};
    for (int c = 0; c < 3; ++c) {
        f.params.rotation.at(0, c) = axes[c].x;
        f.params.rotation.at(1, c) = axes[c].y;
        f.params.rotation.at(2, c) = axes[c].z;
    }
    for (u32 n : {16u, 64u, 128u, 256u}) {
        f.rays.assign(n, {1, 2, 4, 1});
        f.reset();
        f.run();
        constant({1, 2, 4, 1}); // constant incident radiance is stored as E/pi, without an extra pi factor
        for (u32 i = 0; i < n / 16; ++i)
            f.rays[i] = {0, 0, 0, -1};
        f.reset();
        f.run();
        near(f.texel(3, 3), 1, "negative-distance hits must not dilute irradiance");
        constant({1, 2, 4, 1});
        need(f.data[3] == 1, "minority back hits must remain active");
        // Keep the same angular region black but valid: it MUST remain in the denominator.
        for (u32 i = 0; i < n / 16; ++i)
            f.rays[i].w = 1;
        f.reset();
        f.run();
        near(f.texel(3, 3), .765625f, "valid black front hits at fixed back-region fraction");
    }
    const auto direction = [&](u32 i, u32 n) {
        const double z = 1.0 - (2.0 * i + 1.0) / n, r = std::sqrt(1.0 - z * z), phi = 2.399963229728653 * i;
        return f.params.rotation.apply_vector({float(std::cos(phi) * r), float(std::sin(phi) * r), float(z)});
    };
    f.params.rotation = Mat4f::rotation_y(37) * Mat4f::rotation_x(-23);
    f.rays.resize(64);
    double total = 0;
    std::array<double, 3> weighted{};
    for (u32 i = 0; i < f.rays.size(); ++i) {
        auto& v = f.rays[i];
        v = {float(i % 7) / 4, .5f + float(i % 5) / 4, 1.f + float(i % 3), 1};
        if (i % 11 == 0) {
            v = {8, 4, 2, -1}; // invalid samples cannot contribute even if RGB isn't black
            continue;
        }
        const double w = std::max(0.f, dot(normal, direction(i, u32(f.rays.size()))));
        total += w;
        weighted[0] += w * v.x;
        weighted[1] += w * v.y;
        weighted[2] += w * v.z;
    }
    f.reset();
    f.run();
    for (int c = 0; c < 3; ++c)
        near(f.texel(3, 3, c), float(weighted[c] / total), "rotated nonconstant cosine-weighted field");

    f.params.rotation = Mat4f::identity();
    for (u32 backs : {0u, 4u, 5u, 16u}) {
        f.rays.assign(16, {1, 2, 4, 1});
        for (u32 i = 0; i < backs; ++i)
            f.rays[i] = {0, 0, 0, -1};
        f.reset();
        f.run();
        need(f.data[3] == (backs > 4 ? -1 : 1), "classification must use strictly more than 25% backs");
        if (backs == 16)
            constant({0, 0, 0, 0}); // no usable rays must not age a fresh probe
    }
    f.reset({0x4000, 0x4400, 0x4800, 0x4200}); // RGB 2,4,8; three earlier updates
    f.run(); // all back: preserve history while marking inside, but still update distance moments
    constant({2, 4, 8, 3});
    for (float v : f.moments)
        near(v, 1, "back hits still update moments");
    need(f.data[3] == -1, "all-back classification must still run");
    f.rays.assign(16, {1, 2, 4, 1});
    f.params.misc[0] = .9f;
    f.run();
    constant({1.75f, 3.5f, 7, 4}); // keep=min(.9,3/4), including recovery from inside
    need(f.data[3] == 1, "inside probe must recover on front hits");
    f.params.misc[0] = .5f;
    f.run();
    constant({1.375f, 2.75f, 5.5f, 5}); // mature history uses configured hysteresis

    // A light step shortens irradiance history without restarting the age or disturbing visibility.
    f.reset({0x4000, 0x4400, 0x4800, 0x4200});
    f.params.light_history[0] = .25f;
    f.run();
    constant({1.25f, 2.5f, 5, 4});
    for (size_t i = 0; i < f.moments.size(); ++i)
        near(f.moments[i], i % 2 ? .625f : .75f, "light step keeps normal distance history");
    f.params.light_history[0] = 1;

    f.params.misc[0] = 0;
    f.reset();
    f.run();
    constant({1, 2, 4, 1});
    f.rays.assign(16, {3, 6, 12, 1});
    f.params.misc[0] = .9f;
    f.run();
    constant({2, 4, 8, 2}); // second update averages rather than taking 90% history
    f.params.misc[0] = 0;
    f.reset({0x4000, 0x4400, 0x4800, 0x4200}, 0); // asleep
    f.run();
    constant({2, 4, 8, 3});
    need(f.data[3] == 0 && f.moments[0] == .5f && f.moments[1] == .25f, "asleep probe must be untouched");

    f.reset({0x4000, 0x4400, 0x4800, 0x4200});
    for (u32 i = 0; i < 16; ++i)
        f.rays[i] = dot(normal, direction(i, 16)) > 0 ? Vec4f{0, 0, 0, -1} : Vec4f{1, 2, 4, 1};
    f.run();
    for (int c = 0; c < 4; ++c)
        near(f.texel(3, 3, c), std::array<float, 4>{2, 4, 8, 3}[c], "zero valid hemisphere weight keeps history");
    need(f.data[3] == -1, "zero-weight irradiance must not skip classification");

    // Moments depend on abs/clamped distance, independently of irradiance validity.
    f.rays.assign(64, {1, 2, 4, 1});
    for (u32 i = 0; i < 64; ++i)
        f.rays[i].w = i % 3 == 0 ? 1e4f : (i % 3 == 1 ? .5f : 1.f);
    f.reset();
    f.run();
    const auto expected_moments = f.moments;
    for (auto& ray : f.rays)
        ray.w = -std::min(ray.w, 2.f);
    f.reset();
    f.run();
    need(f.moments == expected_moments, "back distances and clamped misses must preserve moment tiles/borders");
    for (bool scheduled : {false, true}) {
        UpdateFixture split(device, scheduled, true);
        const u32 start = scheduled ? 16 : 0;
        split.params.batch[3] = start + 16;
        split.rays.resize(scheduled ? 49 : 32);
        if (scheduled) {
            split.params.adaptive[0] = 48;
            split.params.adaptive[1] = 1;
        }
        const auto update = [&](Vec4f all, Vec4f other) {
            std::fill_n(split.rays.begin() + start, 16, all);
            std::fill_n(split.rays.begin() + start + 16, 16, other);
            split.run();
        };
        split.reset();
        split.params.misc[0] = .9f;
        split.params.light_history[0] = .25f;
        update({10, 6, 2, 1}, {2, 4, 2, 0});
        update({6, 2, 6, 1}, {4, 2, 2, 0});
        // Sun keeps 1/4 of (8,2,0), other sources keep 1/2 of (2,4,2) on the second visit.
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x)
                for (int c = 0; c < 4; ++c) {
                    near(split.texel(x, y, c), std::array<float, 4>{6.5f, 3.5f, 5, 2}[c], "split sunlight response");
                    near(split.texel(x + 8, y, c), std::array<float, 4>{3, 3, 2, 2}[c], "ordinary emission history");
                }
        // Turning a lamp off takes the new emission immediately. Sunlight keeps 2/3 of (3.5,.5,3).
        split.params.light_history[0] = 1.f;
        split.params.emission_history[0] = 0.f;
        update({2, 2, 6, 1}, {0, 0, 0, 0});
        for (int c = 0; c < 4; ++c) {
            near(split.texel(3, 3, c), std::array<float, 4>{3, 1, 4, 3}[c], "lamp switch keeps sun history and age");
            near(split.texel(11, 3, c), std::array<float, 4>{0, 0, 0, 3}[c], "lamp off");
        }
        // Both light sources can change independently on the same visit.
        split.params.light_history[0] = .25f;
        split.params.emission_history[0] = .5f;
        update({9, 7, 10, 1}, {5, 3, 2, 0});
        for (int c = 0; c < 4; ++c) {
            near(split.texel(0, 0, c), std::array<float, 4>{6.25f, 4.75f, 8, 4}[c], "simultaneous response");
            near(split.texel(8, 0, c), std::array<float, 4>{2.5f, 1.5f, 1, 4}[c], "lamp history on border");
        }
        // While muted the second tile keeps gathering its group. A matching restoration uses
        // that estimate exactly once. A different group gets no energy from the hidden lamp.
        split.params.light_history[0] = split.params.emission_history[0] = 1.f;
        split.reset();
        split.params.misc[2] = -7;
        update({5, 2, 0, 1}, {4, 0, 0, 0});
        near(split.texel(3, 3), 1, "muted tile displays sunlight");
        near(split.texel(11, 3), 4, "hidden emitter estimate");
        split.params.misc[2] = 7;
        update({1, 2, 0, 1}, {0, 0, 0, 0});
        near(split.texel(3, 3), 3, "matching lamp restores history even on a missed sample");
        split.params.misc[2] = -7;
        update({5, 2, 0, 1}, {4, 0, 0, 0});
        near(split.texel(3, 3), 1, "return to sunlight alone");
        split.params.misc[2] = 8;
        update({1, 2, 6, 1}, {0, 0, 6, 0});
        near(split.texel(3, 3), 1, "replacement lamp cannot restore hidden red");
        near(split.texel(3, 3, 2), 6, "replacement lamp starts fresh");
        near(split.texel(3, 3, 3), 4, "replacement retains probe age");
        const auto previous = split.irradiance;
        update({0, 0, 0, -1}, {50, 50, 50, 0});
        need(split.irradiance == previous, "zero valid weight preserves both tiles and borders");
        if (scheduled) {
            split.seed(2, 1, std::array<u16, 4>{0, 0, 0, 0xbc00});
            update({0, 0, 0, -1}, {50, 50, 50, 0});
            need(std::all_of(split.irradiance.begin(), split.irradiance.end(), [](float v) { return v == 0; }),
                 "recovery clears both tiles even without valid lighting");
        }
    }
    for (bool scheduled : {false, true}) {
        UpdateFixture banks(device, scheduled, true, true);
        const u32 start = scheduled ? 16 : 0;
        banks.params.batch[3] = start + 16;
        banks.params.misc[0] = .9f;
        banks.params.misc[2] = 7;
        banks.rays.resize(scheduled ? 81 : 64);
        if (scheduled) {
            banks.params.adaptive[0] = 80;
            banks.params.adaptive[1] = 1;
        }
        banks.reset();
        const auto visit = [&](float a, float b, float expected_a, float expected_b, float age) {
            auto first = banks.rays.begin() + start;
            std::fill_n(first, 16, Vec4f{1, 2, 3, 1}); // sunlight plus steady light
            std::fill_n(first + 16, 16, Vec4f{1, 0, 1, 0});
            std::fill_n(first + 32, 16, Vec4f{a, 0, 0, 0});
            std::fill_n(first + 48, 16, Vec4f{0, 0, b, 0});
            banks.run();
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    near(banks.texel(x, y), 1, "base excludes red lamp");
                    near(banks.texel(x, y, 1), 2, "steady sunlight");
                    near(banks.texel(x, y, 2), 3, "base excludes blue lamp");
                    near(banks.texel(x, y, 3), age, "age survives group changes");
                    near(banks.texel(8 + x, y), 1, "ambient remains separate");
                    near(banks.texel(x, 8 + y), expected_a, "unscaled red group including borders");
                    near(banks.texel(8 + x, 8 + y, 2), expected_b, "unscaled blue group including borders");
                    near(banks.texel(x, 8 + y, 3), banks.params.misc[2], "lamp reference generation");
                }
        };
        visit(4, 8, 4, 8, 1);
        visit(0, 0, 2, 4, 2); // missed both lamps, preserve their unscaled estimates
        visit(2, 4, 2, 4, 3);
        banks.params.misc[2] = 8;
        visit(0, 0, 0, 0, 4); // replacement cannot restore either old lamp
    }
    {
        UpdateFixture a(device, true);
        a.params.batch[2] = 16;
        a.params.adaptive[0] = 32;
        a.params.adaptive[1] = 1;
        const auto seed_answers = [&] {
            a.rays.assign(33, {100, 100, 100, 9}); // fixed classification answers must never enter lighting/moments
            for (u32 i = 16; i < 32; ++i)
                a.rays[i] = {1, 2, 3, .5f};
            const std::array<u32, 4> state{1, 0, 63, 0};
            std::memcpy(&a.rays[32], state.data(), 16);
        };
        const auto state = [&] {
            std::array<u32, 4> value;
            std::memcpy(value.data(), &a.rays[32], 16);
            return value;
        };
        const auto field = [&](Vec4f expected) {
            const std::array<float, 4> c{expected.x, expected.y, expected.z, expected.w};
            for (size_t i = 0; i < a.irradiance.size(); ++i)
                near(a.irradiance[i], c[i % 4], "adaptive lighting and copied borders");
        };
        seed_answers();
        a.reset({0x3c00, 0x4000, 0x4200, 0x5400}); // matching RGB, 64 prior lighting updates
        for (int i = 0; i < 8; ++i)
            a.run();
        need(state()[1] == 8 && state()[2] == 71, "eight quiet checks after warmup converge");
        field({1, 2, 3, 72});
        for (size_t i = 0; i < a.moments.size(); ++i)
            near(a.moments[i], i % 2 ? .25f : .5f, "classification distances excluded from moments");
        // A changed signal immediately clears convergence, even with a long history.
        a.rays[16] = {100, 1, 1, .5f};
        a.run();
        need(state()[1] == 0, "radiance variability reactivates a converged probe");
        seed_answers();
        std::array<u32, 4> young{1, 7, 10, 0};
        std::memcpy(&a.rays[32], young.data(), 16);
        a.reset({0x3c00, 0x4000, 0x4200, 0x5400});
        a.run();
        need(state()[1] == 0 && state()[2] == 11, "young probes cannot converge early");
        seed_answers();
        for (u32 i = 0; i < 5; ++i)
            a.rays[i].w = -1;
        a.reset({0x4000, 0x4400, 0x4800, 0x4200});
        a.run();
        field({2, 4, 8, 3});
        need(a.data[3] == -1 && state()[1] == 0 && state()[2] == 0,
             "diagnostic backs classify inside without lighting/history updates");
        // At exactly 25% diagnostic backs the probe remains outside, irrespective of rotating lighting backs.
        seed_answers();
        for (u32 i = 0; i < 4; ++i)
            a.rays[i].w = -1;
        for (u32 i = 16; i < 32; ++i)
            a.rays[i] = {0, 0, 0, -.5f};
        a.reset({0x4000, 0x4400, 0x4800, 0x4200});
        a.run();
        need(a.data[3] == 1 && state()[1] == 0, "only fixed diagnostics classify adaptive probes");
        field({2, 4, 8, 3});
        // Recovery discards the inaccessible old position/history, in the same visit as the new lighting.
        seed_answers();
        a.params.misc[0] = .99f;
        a.reset({0x4000, 0x4400, 0x4800, 0x4200}, 0xbc00);
        a.run();
        need(a.data[3] == 1, "inside-to-outside recovery");
        field({1, 2, 3, 1});
        // A skipped candidate must not touch any atlas; an epoch change overrides that skip.
        seed_answers();
        const std::array<u32, 4> asleep{1, 8, 100, 0x80000007u};
        std::memcpy(&a.rays[32], asleep.data(), 16);
        for (u32 i = 0; i < 16; ++i)
            a.rays[i].w = -1;
        a.reset({0x4000, 0x4400, 0x4800, 0x4200});
        a.run();
        need(a.data[3] == 1 && state() == asleep, "settled skip preserves state and lighting");
        field({2, 4, 8, 3});
        a.params.adaptive[1] = 2;
        a.run();
        need(a.data[3] == -1 && state()[0] == 2, "wake epoch overrides stale skip flags");
    }
    std::cout << "GI update: adaptive diagnostics, convergence, history preservation and recovery pass\n";
    std::cout << "GI update: valid/invalid radiance, rotation, classification, moments, borders and history pass\n";
}

struct Fixture {
    gpu::GpuDevice& device;
    SDL_GPUDevice* d;
    int width, height, hw, hh;
    std::vector<gpu::GpuTexture> inputs;
    gpu::GpuTexture light, slope, coverage;
    SDL_GPUSampler* sampler = nullptr;
    SDL_GPUComputePipeline* pipeline = nullptr;
    std::vector<float> depth, normals, previous_normals, previous_light, probe_data;
    Params params{};
    Fixture(gpu::GpuDevice& dev, int w, int h)
        : device(dev), d(dev.handle()), width(w), height(h), hw((w + 1) / 2), hh((h + 1) / 2) {
        constexpr auto use = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
        inputs.push_back(dev.create_target(w, h, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, use));
        inputs.push_back(dev.create_target(w, h, SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT, use));
        inputs.push_back(dev.create_volume(32, 32, 4, SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, use));
        inputs.push_back(dev.create_volume(64, 64, 4, SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT, use));
        inputs.push_back(dev.create_volume(4, 4, 4, SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, use));
        inputs.push_back(dev.create_target(hw, hh, SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, use));
        inputs.push_back(dev.create_target(hw, hh, SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, use));
        inputs.push_back(dev.create_target(w, h, SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT, use));
        light = dev.create_target(hw, hh, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, use);
        slope = dev.create_target(hw, hh, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, use);
        coverage = dev.create_target(hw, hh, SDL_GPU_TEXTUREFORMAT_R16_FLOAT, use);
        SDL_GPUSamplerCreateInfo sample{};
        sample.min_filter = sample.mag_filter = SDL_GPU_FILTER_LINEAR;
        sample.address_mode_u = sample.address_mode_v = sample.address_mode_w =
            SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        sampler = SDL_CreateGPUSampler(d, &sample);
        auto code = gi_test_shaders("gi_resolve.comp.spv");
        SDL_GPUComputePipelineCreateInfo info{};
        info.code = code.data();
        info.code_size = code.size();
        info.entrypoint = "main";
        info.format = SDL_GPU_SHADERFORMAT_SPIRV;
        info.num_samplers = 8;
        info.num_readwrite_storage_textures = 3;
        info.num_uniform_buffers = 1;
        info.threadcount_x = info.threadcount_y = 8;
        info.threadcount_z = 1;
        pipeline = SDL_CreateGPUComputePipeline(d, &info);
        need(sampler && pipeline, "resolve pipeline unavailable");
        auto camera = Camera3D::look_at({0, 0, 0}, {0, 0, -1});
        camera.projection = Projection3D::Orthographic;
        camera.height = 1;
        camera.z_near = .1f;
        camera.z_far = 10;
        const auto projection = camera.projection_matrix(float(w) / h), inv = projection.inverse();
        const auto world = camera.view().inverse(), vp = projection * camera.view();
        std::memcpy(params.to_world, world.m, 64);
        std::memcpy(params.previous, vp.m, 64);
        params.unproject_xy[0] = inv.at(0, 0);
        params.unproject_xy[1] = inv.at(1, 1);
        params.unproject_xy[2] = inv.at(0, 3);
        params.unproject_xy[3] = inv.at(1, 3);
        params.unproject_zw[0] = inv.at(2, 2);
        params.unproject_zw[1] = inv.at(2, 3);
        params.unproject_zw[2] = inv.at(3, 2);
        params.unproject_zw[3] = inv.at(3, 3);
        params.sizes[0] = hw;
        params.sizes[1] = hh;
        params.sizes[2] = w;
        params.sizes[3] = h;
        params.eye[3] = params.previous_eye[3] = 1;
        params.forward[2] = params.previous_forward[2] = -1;
        for (int i = 0; i < 3; ++i) {
            params.probes.counts[i] = 4;
            params.probes.level[0][i] = -2;
        }
        params.probes.counts[3] = 1;
        params.probes.bias[0] = .3f;
        params.probes.bias[1] = .1f;
        params.probes.bias[2] = params.probes.bias[3] = params.probes.level[0][3] = 1;
        params.probes.centre[3] = -1;
        depth.assign(w * h, projection.apply_projective({0, 0, -1}).z);
        normals.assign(w * h * 2, 0);
        previous_normals = normals;
        previous_light.assign(hw * hh * 4, 3);
        for (int i = 0; i < hw * hh; ++i)
            previous_light[i * 4 + 3] = 1;
        probe_data.assign(4 * 4 * 4 * 4, 0);
        for (int i = 0; i < 64; ++i)
            probe_data[i * 4 + 3] = 1;
        std::vector<float> ir(32 * 32 * 4 * 4, 1), moments(64 * 64 * 4 * 2), sl(hw * hh * 4, 0);
        for (size_t i = 0; i < moments.size(); i += 2) {
            moments[i] = 100;
            moments[i + 1] = 10000;
        }
        for (int i = 0; i < hw * hh; ++i)
            sl[i * 4 + 3] = 1;
        upload(2, 32, 32, 4, ir);
        upload(3, 64, 64, 4, moments);
        upload(6, hw, hh, 1, sl);
    }
    ~Fixture() {
        if (pipeline)
            SDL_ReleaseGPUComputePipeline(d, pipeline);
        if (sampler)
            SDL_ReleaseGPUSampler(d, sampler);
    }
    void upload(int input, int w, int h, int layers, const std::vector<float>& values) {
        SDL_GPUTransferBufferCreateInfo info{.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,
                                             .size = u32(values.size() * 4)};
        auto* transfer = SDL_CreateGPUTransferBuffer(d, &info);
        need(transfer, "upload buffer unavailable");
        auto* mapped = SDL_MapGPUTransferBuffer(d, transfer, false);
        need(mapped, "upload map failed");
        std::memcpy(mapped, values.data(), values.size() * 4);
        SDL_UnmapGPUTransferBuffer(d, transfer);
        auto* cmd = SDL_AcquireGPUCommandBuffer(d);
        need(cmd, "upload command failed");
        auto* pass = SDL_BeginGPUCopyPass(cmd);
        need(pass, "upload pass failed");
        SDL_GPUTextureTransferInfo source{
            .transfer_buffer = transfer, .pixels_per_row = u32(w), .rows_per_layer = u32(h)};
        SDL_GPUTextureRegion target{.texture = inputs[input].handle(), .w = u32(w), .h = u32(h), .d = u32(layers)};
        SDL_UploadToGPUTexture(pass, &source, &target, false);
        SDL_EndGPUCopyPass(pass);
        complete(d, cmd);
        SDL_ReleaseGPUTransferBuffer(d, transfer);
    }
    void old_normal(int x, int y, float nx, float ny) {
        previous_normals[(y * width + x) * 2] = nx;
        previous_normals[(y * width + x) * 2 + 1] = ny;
    }
    std::array<float, 4> run(int x = 1, int y = 1) {
        upload(0, width, height, 1, depth);
        upload(1, width, height, 1, normals);
        upload(4, 4, 4, 4, probe_data);
        upload(5, hw, hh, 1, previous_light);
        upload(7, width, height, 1, previous_normals);
        auto* cmd = SDL_AcquireGPUCommandBuffer(d);
        need(cmd, "resolve command failed");
        const std::array<SDL_GPUStorageTextureReadWriteBinding, 3> targets{
            {{.texture = light.handle()}, {.texture = slope.handle()}, {.texture = coverage.handle()}}};
        auto* pass = SDL_BeginGPUComputePass(cmd, targets.data(), 3, nullptr, 0);
        need(pass, "resolve pass failed");
        std::vector<SDL_GPUTextureSamplerBinding> samples;
        for (auto& input : inputs)
            samples.push_back({input.handle(), sampler});
        SDL_BindGPUComputePipeline(pass, pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, samples.data(), 8);
        SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
        SDL_DispatchGPUCompute(pass, (hw + 7) / 8, (hh + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
        complete(d, cmd);
        SDL_GPUTransferBufferCreateInfo info{.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = u32(hw * hh * 8)};
        auto* transfer = SDL_CreateGPUTransferBuffer(d, &info);
        need(transfer, "download buffer unavailable");
        cmd = SDL_AcquireGPUCommandBuffer(d);
        auto* copy = SDL_BeginGPUCopyPass(cmd);
        need(copy, "download pass failed");
        SDL_GPUTextureRegion source{.texture = light.handle(), .w = u32(hw), .h = u32(hh), .d = 1};
        SDL_GPUTextureTransferInfo target{
            .transfer_buffer = transfer, .pixels_per_row = u32(hw), .rows_per_layer = u32(hh)};
        SDL_DownloadFromGPUTexture(copy, &source, &target);
        SDL_EndGPUCopyPass(copy);
        complete(d, cmd);
        auto* bytes = static_cast<const u16*>(SDL_MapGPUTransferBuffer(d, transfer, false));
        need(bytes, "download map failed");
        std::array<float, 4> value{};
        for (int c = 0; c < 4; ++c)
            value[c] = half(bytes[(y * hw + x) * 4 + c]);
        SDL_UnmapGPUTransferBuffer(d, transfer);
        SDL_ReleaseGPUTransferBuffer(d, transfer);
        for (float v : value)
            need(std::isfinite(v), "nonfinite resolve output");
        return value;
    }
};
} // namespace

namespace {
float coverage_at(Fixture& f) {
    SDL_GPUTransferBufferCreateInfo info{.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = u32(f.hw * f.hh * 2)};
    auto* transfer = SDL_CreateGPUTransferBuffer(f.d, &info);
    need(transfer, "coverage buffer unavailable");
    auto* cmd = SDL_AcquireGPUCommandBuffer(f.d);
    auto* pass = SDL_BeginGPUCopyPass(cmd);
    need(pass, "coverage copy unavailable");
    SDL_GPUTextureRegion source{.texture = f.coverage.handle(), .w = u32(f.hw), .h = u32(f.hh), .d = 1};
    SDL_GPUTextureTransferInfo target{
        .transfer_buffer = transfer, .pixels_per_row = u32(f.hw), .rows_per_layer = u32(f.hh)};
    SDL_DownloadFromGPUTexture(pass, &source, &target);
    SDL_EndGPUCopyPass(pass);
    complete(f.d, cmd);
    auto* bytes = static_cast<const u16*>(SDL_MapGPUTransferBuffer(f.d, transfer, false));
    need(bytes, "coverage map unavailable");
    const float result = half(bytes[f.hw + 1]);
    SDL_UnmapGPUTransferBuffer(f.d, transfer);
    SDL_ReleaseGPUTransferBuffer(f.d, transfer);
    return result;
}

void resolve_contracts(Window& window) {
    gpu::GpuDevice device(window);
    gpu_ready = true;
    {
        Fixture f(device, 8, 8);
        f.params.previous_eye[3] = 0;
        f.inputs[2] = device.create_volume(64, 64, 4, SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT,
                                           SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        std::vector<float> ir(64 * 64 * 4 * 4, 1);
        for (int z = 0; z < 4; ++z)
            for (int y = 32; y < 64; ++y)
                for (int x = 0; x < 64; ++x) {
                    const int at = ((z * 64 + y) * 64 + x) * 4;
                    ir[at] = ir[at + 1] = ir[at + 2] = x < 32 ? 2 : 4;
                    ir[at + 3] = 7;
                }
        f.upload(2, 64, 64, 4, ir);
        const auto check = [&](Vec4f a, Vec4f b, std::array<float, 3> expected) {
            f.params.emission_scale = {a, b};
            const auto light = f.run();
            for (int c = 0; c < 3; ++c)
                // Filtered sums can round down to the adjacent RGBA16F value.
                need(std::abs(light[c] - expected[c]) <= expected[c] / 1024.f,
                     "resolve lamp gains, channel " + std::to_string(c) + " expected " + std::to_string(expected[c]) +
                         ", got " + std::to_string(light[c]));
            need(std::abs(coverage_at(f) - 1) < .001f, "gains preserve probe coverage");
        };
        check({1, 1, 1, 7}, {1, 1, 1, 7}, {7, 7, 7});
        check({.5f, 0, 2, 7}, {.25f, 1, .5f, 7}, {3, 5, 7});
        check({0, 0, 0, 7}, {1, 1, 1, 8}, {1, 1, 1}); // one dark, one stale
    }
    for (const std::string name : {"visible", "blocked", "dark", "missing", "background"}) {
        Fixture f(device, 8, 8);
        f.params.previous_eye[3] = 0;
        float expected = 1, coverage = 1;
        if (name == "blocked") {
            // Bright probes whose moment field completely occludes the receiver must not normalize to full light, and
            // give up seven tenths of their share (the caller's ambient takes that: dim, not black).
            f.upload(3, 64, 64, 4, std::vector<float>(64 * 64 * 4 * 2, 0));
            expected = 0;
            coverage = 0.3f;
        } else if (name == "dark") {
            f.upload(2, 32, 32, 4, std::vector<float>(32 * 32 * 4 * 4, 0));
            expected = 0;
        } else if (name == "missing") {
            for (size_t i = 3; i < f.probe_data.size(); i += 4)
                f.probe_data[i] = 0;
            expected = coverage = 0;
        } else if (name == "background") {
            std::fill(f.depth.begin(), f.depth.end(), 0);
            expected = coverage = 0;
        }
        const auto light = f.run();
        for (int c = 0; c < 3; ++c)
            need(std::abs(light[c] - expected) < .001f, name + ": wrong raw GI");
        need(std::abs(coverage_at(f) - coverage) < .001f, name + ": wrong coverage");
        std::cout << "GI resolve " << name << ": light " << light[0] << ", coverage " << coverage << '\n';
    }
}

void surface_history_contracts(Window& window) {
    gpu::GpuDevice device(window);
    gpu_ready = true;
    for (const std::string name :
         {"accept", "reject_normal", "partial_footprint", "mixed_receiver", "smooth", "motion_marker", "thin_receiver",
          "depth_reject", "offscreen", "camera_reprojection", "no_history", "background", "no_support", "odd_extent"}) {
        const bool odd = name == "odd_extent";
        Fixture f(device, odd ? 7 : 8, odd ? 5 : 8);
        float expected = 2.7f;
        int x = 1, y = 1;
        if (name == "reject_normal" || name == "partial_footprint") {
            for (int yy = 0; yy < f.height; ++yy)
                for (int xx = 0; xx < f.width; ++xx)
                    f.old_normal(xx, yy, 0, 1);
            expected = 1;
            if (name == "partial_footprint") {
                for (int yy = 2; yy < 4; ++yy)
                    for (int xx = 2; xx < 4; ++xx)
                        f.old_normal(xx, yy, 0, 0);
                for (int i = 0; i < f.hw * f.hh; ++i)
                    for (int c = 0; c < 3; ++c)
                        f.previous_light[i * 4 + c] = i == f.hw + 1 ? 3 : 9;
                expected = 2.7f;
            }
        } else if (name == "mixed_receiver") {
            // One differently facing pixel invalidates each half-resolution history estimate.
            for (int yy = 0; yy < f.height; yy += 2)
                for (int xx = 0; xx < f.width; xx += 2)
                    f.old_normal(xx, yy, 0, 1);
            expected = 1;
        } else if (name == "smooth") {
            for (int yy = 0; yy < f.height; ++yy)
                for (int xx = 0; xx < f.width; ++xx)
                    f.old_normal(xx, yy, ((xx + yy) % 3 - 1) * .08f, 0);
        } else if (name == "motion_marker") {
            for (int yy = 0; yy < f.height; ++yy)
                for (int xx = 0; xx < f.width; ++xx)
                    f.old_normal(xx, yy, 0, 4);
        } else if (name == "thin_receiver") {
            auto camera = Camera3D::look_at({0, 0, 0}, {0, 0, -1});
            camera.projection = Projection3D::Orthographic;
            camera.height = 1;
            camera.z_near = .1f;
            camera.z_far = 10;
            const auto projection = camera.projection_matrix(1);
            std::fill(f.depth.begin(), f.depth.end(), projection.apply_projective({0, 0, -1.05f}).z);
            f.depth[3 * f.width + 3] = projection.apply_projective({0, 0, -1}).z;
            f.normals[(3 * f.width + 3) * 2 + 1] = 1;
            for (int yy = 0; yy < f.height; ++yy)
                for (int xx = 0; xx < f.width; ++xx)
                    f.old_normal(xx, yy, 0, 1);
        } else if (name == "depth_reject") {
            for (int i = 0; i < f.hw * f.hh; ++i)
                f.previous_light[i * 4 + 3] = 10;
            expected = 1;
        } else if (name == "offscreen" || name == "camera_reprojection") {
            Mat4f previous;
            std::memcpy(previous.m, f.params.previous, sizeof(previous.m));
            previous.at(0, 3) += name == "offscreen" ? 4.f : .5f;
            std::memcpy(f.params.previous, previous.m, sizeof(previous.m));
            if (name == "offscreen") {
                expected = 1;
            } else {
                for (int yy = 0; yy < f.hh; ++yy)
                    for (int c = 0; c < 3; ++c)
                        f.previous_light[(yy * f.hw + 2) * 4 + c] = 7;
                // Shifted footprint: .25*3 + .75*7, blended .85 with current 1.
                expected = 5.25f;
            }
        } else if (name == "no_history") {
            f.params.previous_eye[3] = 0;
            expected = 1;
        } else if (name == "background") {
            std::fill(f.depth.begin(), f.depth.end(), 0);
            expected = 0;
        } else if (name == "no_support") {
            std::fill(f.probe_data.begin(), f.probe_data.end(), 0);
            expected = 0;
        } else if (odd) {
            x = f.hw - 1;
            y = f.hh - 1;
        }
        const auto light = f.run(x, y);
        for (int c = 0; c < 3; ++c)
            need(std::abs(light[c] - expected) < .012f, name + ": wrong history blend");
        if (name == "background")
            need(light[3] == 0, "stale background history depth");
        if (name == "no_support")
            need(light[3] < 0, "unsupported receiver reused history");
        std::cout << "GI surface history " << name << ": light " << light[0] << '\n';
    }
}

#ifdef KIN_TEST_GI_HISTORY_WRAP
struct ObservedPass {
    SDL_GPUCommandBuffer* commands = nullptr;
    SDL_GPUTexture* coverage = nullptr;
};
struct Observer {
    SDL_GPUComputePipeline* resolve = nullptr;
    SDL_GPUTexture* coverage = nullptr;
    std::unordered_map<SDL_GPUComputePass*, ObservedPass> passes;
    std::unordered_map<SDL_GPUCommandBuffer*, bool> active;
    std::vector<bool> keeps;
    bool fail_resolve = false, fail_main = false, resolved_this_frame = false;
} observer;
u64 hash_code(const void* code, size_t size) {
    u64 value = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i)
        value = (value ^ static_cast<const u8*>(code)[i]) * 1099511628211ull;
    return value;
}

void history_contracts(Window& window) {
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    auto backend = make_render_backend(window, false, true, true);
#else
    auto backend = make_render_backend(window, false, true);
#endif
    need(backend && backend->name() == "SDL_GPU", "SDL_GPU renderer required");
    Renderer2D renderer{std::move(backend)};
    Renderer3D r3d{renderer};
    need(r3d.capabilities().global_illumination && r3d.capabilities().temporal_aa, "GI and TAA required");
    gpu_ready = true;
    auto view = r3d.create_view({96, 72}, {.samples = 1}).value_or({});
    auto other = r3d.create_view({96, 72}, {.samples = 1}).value_or({});
    auto floor = r3d.create_mesh(meshes::box({4, .1f, 4})).value_or({});
    need(view && other && floor, "history fixture unavailable");
    Scene3D scene;
    scene.camera = Camera3D::look_at({0, 2, 4}, {});
    scene.taa.enabled = true;
    scene.lights.sun.color = {};
    scene.lights.ambient = {.2f, .2f, .2f};
    scene.global_illumination = {.enabled = true, .area = {{-3, -1, -3}, {3, 3, 3}}, .cell = .2f};
    scene.global_illumination.probes.per_render = 256;
    need(scene.draw(floor, {}, {.color = colors::white}).ok(), "floor draw failed");
    unsigned frame = 0;
    const auto draw = [&](View3D& target, int expected_history, bool success = true) {
        const auto count = observer.keeps.size();
        observer.resolved_this_frame = false;
        renderer.clear(colors::black);
        const bool rendered = r3d.render(target, scene).ok();
        need(rendered == success, "unexpected render result");
        need(observer.keeps.size() == count + size_t(expected_history >= 0),
             "frame " + std::to_string(frame) + ": expected history " + std::to_string(expected_history) +
                 ", observed resolves " + std::to_string(observer.keeps.size() - count) + ", resolved " +
                 std::to_string(r3d.debug_stats().gi_resolved));
        if (expected_history >= 0)
            need(observer.keeps.back() == bool(expected_history), "GI history eligibility mismatch");
        renderer.present();
        ++frame;
    };
    draw(view, 0);
    draw(view, 1);
    view.reset_history();
    draw(view, 0);
    draw(view, 1);
    scene.camera.position.x += .5f;
    view.reset_history();
    draw(view, 0);
    draw(view, 1);
    scene.taa.enabled = false;
    draw(view, 0);
    scene.taa.enabled = true;
    draw(view, 0);
    draw(view, 1);
    scene.global_illumination.enabled = false;
    draw(view, -1);
    scene.global_illumination.enabled = true;
    draw(view, 0);
    draw(view, 1);
    scene.global_illumination.probes.enabled = false;
    draw(view, -1);
    scene.global_illumination.probes.enabled = true;
    draw(view, 0);
    draw(view, 1);
    need(r3d.resize(view, {95, 73}).ok(), "resize failed");
    draw(view, 0);
    draw(view, 1);
    draw(other, 0);
    draw(view, 1);
    draw(other, 1);
    draw(view, 1); // select this view's coverage target before injecting its resolve failure
    // A resolve pass may fail while the rest of the frame still advances TAA.
    observer.fail_resolve = true;
    draw(view, -1);
    need(!observer.fail_resolve, "resolve failure was not exercised");
    draw(view, 0);
    draw(view, 1);
    // A later main-pass failure must discard GI history even though resolve already recorded successfully.
    observer.fail_main = true;
    draw(view, 1, false);
    need(!observer.fail_main, "main-pass failure was not exercised");
    draw(view, 0);
    draw(view, 1);
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    scene.global_illumination.emitters = GiEmitters3D::Probes;
    scene.global_illumination.probes.native_ray_query = true;
    scene.global_illumination.probes.native_adaptive_history = true;
    Material3D lamp;
    lamp.native_emission_group = Material3D::EmissionGroup::A;
    lamp.set_emission({1, 1, 1});
    need(scene.set_draw_material(0, lamp).ok(), "add grouped lamp");
    view.reset_history();
    draw(view, 0);
    if (r3d.debug_stats().ray_gi_active) {
        draw(view, 1);
        lamp.set_emission({1, .5f, .25f});
        need(scene.set_draw_material(0, lamp).ok(), "change grouped lamp colour");
        draw(view, 0); // previous resolved GI already contains untinted light
        draw(view, 1);
        need(r3d.debug_stats().ray_gi_active, "retained native GI after tint");
        std::cout << "GI history discards old group gains for one frame\n";
    }
#endif
    std::cout << "GI history: reset, cut, toggles, resize, two views, failed resolve and failed frame pass\n";
}
#endif
} // namespace

#ifdef KIN_TEST_GI_HISTORY_WRAP
extern "C" {
SDL_GPUComputePipeline* SDLCALL __real_SDL_CreateGPUComputePipeline(SDL_GPUDevice*,
                                                                    const SDL_GPUComputePipelineCreateInfo*);
SDL_GPUComputePass* SDLCALL __real_SDL_BeginGPUComputePass(SDL_GPUCommandBuffer*,
                                                           const SDL_GPUStorageTextureReadWriteBinding*, Uint32,
                                                           const SDL_GPUStorageBufferReadWriteBinding*, Uint32);
void SDLCALL __real_SDL_BindGPUComputePipeline(SDL_GPUComputePass*, SDL_GPUComputePipeline*);
void SDLCALL __real_SDL_PushGPUComputeUniformData(SDL_GPUCommandBuffer*, Uint32, const void*, Uint32);
void SDLCALL __real_SDL_EndGPUComputePass(SDL_GPUComputePass*);
SDL_GPURenderPass* SDLCALL __real_SDL_BeginGPURenderPass(SDL_GPUCommandBuffer*, const SDL_GPUColorTargetInfo*, Uint32,
                                                         const SDL_GPUDepthStencilTargetInfo*);

SDL_GPUComputePipeline* SDLCALL __wrap_SDL_CreateGPUComputePipeline(SDL_GPUDevice* device,
                                                                    const SDL_GPUComputePipelineCreateInfo* info) {
    auto* pipeline = __real_SDL_CreateGPUComputePipeline(device, info);
    const auto code = gi_test_shaders("gi_resolve.comp.spv");
    if (!code.empty() && hash_code(info->code, info->code_size) == hash_code(code.data(), code.size()))
        observer.resolve = pipeline;
    return pipeline;
}
SDL_GPUComputePass* SDLCALL __wrap_SDL_BeginGPUComputePass(SDL_GPUCommandBuffer* commands,
                                                           const SDL_GPUStorageTextureReadWriteBinding* textures,
                                                           Uint32 count,
                                                           const SDL_GPUStorageBufferReadWriteBinding* buffers,
                                                           Uint32 buffer_count) {
    if (observer.fail_resolve && count == 3 && textures[2].texture == observer.coverage) {
        observer.fail_resolve = false;
        return nullptr;
    }
    auto* pass = __real_SDL_BeginGPUComputePass(commands, textures, count, buffers, buffer_count);
    if (pass)
        observer.passes[pass] = {commands, count == 3 ? textures[2].texture : nullptr};
    return pass;
}
void SDLCALL __wrap_SDL_BindGPUComputePipeline(SDL_GPUComputePass* pass, SDL_GPUComputePipeline* pipeline) {
    const auto p = observer.passes.at(pass);
    const bool selected = observer.resolve && pipeline == observer.resolve;
    observer.active[p.commands] = selected;
    if (selected)
        observer.coverage = p.coverage;
    __real_SDL_BindGPUComputePipeline(pass, pipeline);
}
void SDLCALL __wrap_SDL_PushGPUComputeUniformData(SDL_GPUCommandBuffer* commands, Uint32 slot, const void* data,
                                                  Uint32 size) {
    if (observer.active[commands]) {
        need(slot == 0 && size == sizeof(Params), "resolve uniform layout drift");
        Params p;
        std::memcpy(&p, data, sizeof(p));
        need(p.previous_eye[3] == 0 || p.previous_eye[3] == 1, "invalid GI history bit");
        observer.keeps.push_back(p.previous_eye[3] != 0);
        observer.resolved_this_frame = true;
    }
    __real_SDL_PushGPUComputeUniformData(commands, slot, data, size);
}
void SDLCALL __wrap_SDL_EndGPUComputePass(SDL_GPUComputePass* pass) {
    observer.active[observer.passes.at(pass).commands] = false;
    observer.passes.erase(pass);
    __real_SDL_EndGPUComputePass(pass);
}
SDL_GPURenderPass* SDLCALL __wrap_SDL_BeginGPURenderPass(SDL_GPUCommandBuffer* commands,
                                                         const SDL_GPUColorTargetInfo* colours, Uint32 count,
                                                         const SDL_GPUDepthStencilTargetInfo* depth) {
    if (observer.fail_main && observer.resolved_this_frame) {
        observer.fail_main = false;
        return nullptr;
    }
    return __real_SDL_BeginGPURenderPass(commands, colours, count, depth);
}
}
#endif

int main(int argc, char** argv) {
    try {
        App app;
        auto& window = app.create_window({.title = "GI regression checks", .width = 96, .height = 72, .hidden = true});
        if (argc == 1)
            resolve_contracts(window);
        else if (std::string(argv[1]) == "update")
            update_contracts(window);
        else if (std::string(argv[1]) == "surface-history")
            surface_history_contracts(window);
#ifdef KIN_TEST_GI_HISTORY_WRAP
        else if (std::string(argv[1]) == "history")
            history_contracts(window);
#endif
        else
            return 2;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        const char* required = std::getenv("KIN_REQUIRE_GPU_TESTS");
        if (!gpu_ready && !(required && *required && std::strcmp(required, "0") != 0))
            return 77;
        return 1;
    }
}
