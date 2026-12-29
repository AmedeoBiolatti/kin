// Raw GI checks use controlled rays and probe fields so beauty shading cannot hide errors.
#include "../engine/src/renderer/gpu/gpu_device.hpp"
#include "../engine/src/renderer/gpu/gpu_shader_features.hpp"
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
#include <unordered_set>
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
void upload_texture(gpu::GpuDevice& device, gpu::GpuTexture& texture, int w, int h, int layers, const void* data,
                    u32 bytes) {
    auto* d = device.handle();
    SDL_GPUTransferBufferCreateInfo info{.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = bytes};
    auto* transfer = SDL_CreateGPUTransferBuffer(d, &info);
    need(transfer, "upload buffer unavailable");
    auto* mapped = SDL_MapGPUTransferBuffer(d, transfer, false);
    need(mapped, "upload map failed");
    std::memcpy(mapped, data, bytes);
    SDL_UnmapGPUTransferBuffer(d, transfer);
    auto* cmd = SDL_AcquireGPUCommandBuffer(d);
    need(cmd, "upload command failed");
    auto* pass = SDL_BeginGPUCopyPass(cmd);
    need(pass, "upload pass failed");
    SDL_GPUTextureTransferInfo source{.transfer_buffer = transfer, .pixels_per_row = u32(w), .rows_per_layer = u32(h)};
    SDL_GPUTextureRegion target{.texture = texture.handle(), .w = u32(w), .h = u32(h), .d = u32(layers)};
    SDL_UploadToGPUTexture(pass, &source, &target, false);
    SDL_EndGPUCopyPass(pass);
    complete(d, cmd);
    SDL_ReleaseGPUTransferBuffer(d, transfer);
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
        struct Opening {
            Vec4f area, history;
            Vec4f channels{1, 1, 1, 0};
        } openings[16]{};
        u32 adaptive[4]{};
    } params;
    static_assert(sizeof(Uniforms) == 1024);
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
        textures[0] =
            dev.create_volume(split ? 16 : 8, groups ? 16 : 8, 1, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, use);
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
    // A black disk in uniform light. Its cosine-weighted fraction at a point on its axis is
    // radius² / (radius² + depth²). The probe sees a larger disk than the receiver behind it.
    {
        constexpr float radius = .8f, depth = 2.f;
        f.rays.assign(256, {1, 0, 1, 1e4f});
        for (u32 i = 0; i < f.rays.size(); ++i) {
            const float cosine = dot(normal, direction(i, u32(f.rays.size())));
            if (cosine > depth / std::sqrt(depth * depth + radius * radius))
                f.rays[i] = {0, 1, 1, depth / cosine};
        }
        // Red measures the unoccluded sky, green the complementary bright disk, blue a constant field.
        const auto disk = [&](float behind) {
            const float d = depth + behind;
            const float fraction = radius * radius / (radius * radius + d * d);
            need(std::abs(f.texel(3, 3) - (1 - fraction)) < .007f, "incorrect indirect disk shadow");
            need(std::abs(f.texel(3, 3, 1) - fraction) < .007f, "incorrect indirect disk light");
            near(f.texel(3, 3, 2), 1, "distance weighting changed a constant field");
        };
        f.reset();
        f.run();
        disk(0);
        const auto moments = f.moments;
        f.params.probes.bias[0] = .25f;
        f.reset();
        f.run();
        disk(.25f);
        f.reset();
        // Relocation by (-1, -1, 4) / 16 along the atlas normal, stored as half floats.
        f.seed(2, 1, std::array<u16, 4>{0xac00, 0xac00, 0x3400, 0x3c00});
        f.run();
        disk(.25f + std::sqrt(18.f) / 16);
        need(f.moments == moments, "irradiance correction moved visibility distances");

        // A wall just behind the probe is the receiver. The bias and relocation together
        // would put the receiver behind that wall and shrink the nearby disk too much.
        constexpr float gap = .2f;
        f.params.probes.level[0][3] = depth;
        for (u32 i = 0; i < f.rays.size(); ++i) {
            const float cosine = dot(normal, direction(i, u32(f.rays.size())));
            if (cosine < 0)
                f.rays[i].w = gap / -cosine;
        }
        f.reset();
        f.seed(2, 1, std::array<u16, 4>{0xac00, 0xac00, 0x3400, 0x3c00});
        f.run();
        disk(gap);
        f.params.probes.level[0][3] = 1;
        f.params.probes.bias[0] = 0;
    }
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
    constant({1.75f, 3.5f, 7, 4});                                   // keep=min(.9,3/4), including recovery from inside
    need(f.data[3] >= 1, "inside probe must recover on front hits"); // (past 1: its usual noise)
    f.params.misc[0] = .5f;
    f.run();
    constant({1.375f, 2.75f, 5.5f, 5}); // mature history uses configured hysteresis

    // A changed opening affects irradiance only near its receiving end. The visibility
    // moments still describe the local walls and keep their usual history.
    f.params.misc[0] = .9f;
    f.params.misc[3] = 2;
    f.params.openings[0] = {{0, 0, 0, 2}, {1, .2f, .2f, .2f}}; // this level has already settled
    for (bool nearby : {false, true}) {
        f.params.openings[1] = {{nearby ? 1.f : 10.f, 0, 0, 2}, {.36f, .6f, .6f, .6f}};
        f.reset({0x4000, 0x4400, 0x4800, 0x4200});
        f.run();
        near(f.moments[0], .625f, "opening change preserves distance history");
        near(f.moments[1], .4375f, "opening change preserves squared distance history");
        if (nearby)
            near(f.texel(3, 3), 1.36f, "nearby opening uses this level's irradiance history");
        else
            constant({1.75f, 3.5f, 7, 4});
    }
    // Two nearby beams overlap. Only the red one has been blocked.
    f.params.openings[1].channels = {1, 0, 0, 0};
    f.reset({0x4000, 0x4400, 0x4800, 0x4200});
    f.run();
    constant({1.36f, 3.5f, 7, 4});
    // Halfway through the reach beyond the first spacing, the red cap is halfway
    // back to unrestricted. The other channels and visibility keep their normal ages.
    f.params.openings[1].area.x = 2;
    f.reset({0x4000, 0x4400, 0x4800, 0x4200});
    f.run();
    constant({1.68f, 3.5f, 7, 4});
    near(f.moments[0], .625f, "a fading opening preserves distance history");
    // For a reach of eight spacings, the fade spans four beyond the first one.
    // Keep a fast response close to the opening, then restore distant bounce.
    f.params.openings[1].area.w = 8;
    f.reset({0x4000, 0x4400, 0x4800, 0x4200});
    f.run();
    constant({1.46f, 3.5f, 7, 4});
    f.params.openings[1].area.x = 3;
    f.reset({0x4000, 0x4400, 0x4800, 0x4200});
    f.run();
    constant({1.68f, 3.5f, 7, 4});
    // Just inside the radius the ordinary history limit already wins.
    f.params.openings[1].area = {2.99f, 0, 0, 2};
    f.reset({0x4000, 0x4400, 0x4800, 0x4200});
    f.run();
    constant({1.75f, 3.5f, 7, 4});
    f.params.misc[3] = 0;
    f.params.misc[0] = .5f;

    // After the sun or a lamp changed, a probe whose light moved by more than its usual noise starts its lighting
    // history again. Its distances keep theirs. Others, and other levels, go on as ever.
    {
        f.params.misc[0] = .9f;
        const auto settle = [&](float swing) {
            f.params.batch[0] = 0;
            f.reset({0x4000, 0x4400, 0x4800, 0x4200});
            for (int i = 0; i < 24; ++i) {
                const float k = i % 2 ? 1 + swing : 1 - swing;
                f.rays.assign(16, {2 * k, 4 * k, 8 * k, 1});
                f.run();
            }
        };
        for (u32 levels : {0u, 1u, 2u}) {
            settle(0);
            f.rays.assign(16, {1, 2, 4, .5f});
            f.params.batch[0] = levels;
            f.run();
            if (levels == 1)
                constant({1, 2, 4, 1});
            else
                constant({1.9f, 3.8f, 7.6f, 28});
            need(f.moments[0] > .9f, "a lighting change keeps the distance history");
        }
        settle(0);
        f.rays.assign(16, {1.94f, 3.88f, 7.76f, 1});
        f.params.batch[0] = 1;
        f.run();
        near(f.texel(3, 3, 3), 28, "a small change keeps the lighting history");
        settle(.2f); // each update is a fifth off: another as far is noise, one three times as far is not
        const float before = f.texel(3, 3);
        f.rays.assign(16, {2.4f, 4.8f, 9.6f, 1});
        f.params.batch[0] = 1;
        f.run();
        near(f.texel(3, 3), .9f * before + .24f, "usual noise keeps the lighting history");
        f.rays.assign(16, {.8f, 1.6f, 3.2f, 1});
        f.run();
        constant({.8f, 1.6f, 3.2f, 1});
        f.params.batch[0] = 0;
        f.params.misc[0] = .5f;
        f.rays.assign(16, {1, 2, 4, 1});
    }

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

    // The batch now covers only the first of two levels. Feed increasing radiance
    // to the same probe as the room lights up. Distance averaging is independent.
    f.params.probes.bias[3] = 2;
    f.reset({0x3c00, 0x4000, 0x4400, 0x3c00}); // first visit saw (1, 2, 4)
    f.rays.assign(16, {4, 8, 16, 1});
    f.run();
    constant({3, 6, 12, 2});
    near(f.moments[0], .75f, "second visit keeps half the previous distance");
    f.rays.assign(16, {5, 10, 20, 1});
    f.run();
    constant({4, 8, 16, 3});
    f.rays.assign(16, {2, 4, 8, 1});
    f.run();
    constant({3.5f, 7, 14, 4}); // fourth visit resumes the usual age limit
    f.params.probes.bias[3] = 1;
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
        if (!scheduled) {
            // A shutter blocks a red beam. Keep half of the previous sky (including
            // its red), half of the green lamp and just a quarter of the red lamp.
            split.params.misc[3] = 1;
            split.params.openings[0] = {{0, 0, 0, 8}, {.25f, 1, 1, 1}, {1, 0, 0, 0}};
            update({10, 6, 2, 1}, {4, 4, 0, 0});
            update({2, 2, 6, 1}, {0, 0, 0, 0});
            for (int c = 0; c < 4; ++c) {
                near(split.texel(3, 3, c), std::array<float, 4>{5, 4, 4, 2}[c], "shutter preserves sky history");
                near(split.texel(8, 0, c), std::array<float, 4>{1, 2, 0, 2}[c], "per-channel lamp history");
            }
            split.params.misc[3] = 0;
            update({2, 2, 6, 1}, {0, 0, 0, 0});
            near(split.texel(0, 0), 4, "expired shutter restores normal history");
            near(split.texel(11, 3), 2.f / 3, "lamp history retains its age");
            split.reset();

            // A moving lamp loses red completely and dims green slightly. A noisy blue sky
            // sample arrives on the same visit. Only the lamp should respond quickly.
            for (int i = 0; i < 16; ++i)
                update({10, 6, 2, 1}, {4, 4, 0, 0});
            split.params.batch[0] = 1u << max_gi_levels;
            update({6, 5, 4, .5f}, {0, 3, 0, 0});
            near(split.texel(3, 3, 3), 17, "lamp motion preserves probe age");
            near(split.texel(3, 3, 2), 2.2f, "lamp motion preserves the sky blend");
            near(split.moments[0], .95f, "lamp motion preserves distance history");
            const float red = split.texel(11, 3);
            need(red > 0 && red < 1, "a departing beam fades on the first visit");
            need(split.texel(11, 3, 1) - 3 > red / 4, "a smaller lamp change retains more history");
            update({6, 5, 2, 1}, {0, 3, 0, 0});
            need(split.texel(11, 3) < .17f, "a departing beam clears within two visits");
            near(split.texel(3, 3), 6 + split.texel(11, 3), "unrelated red survives the departing lamp");
            split.params.batch[0] = 0;
            split.reset();
        }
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
    int width, height, hw, hh, coverage_channels = 2;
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
        coverage = dev.create_target(hw, hh, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, use);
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
        upload_texture(device, inputs[input], w, h, layers, values.data(), u32(values.size() * sizeof(float)));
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
        return read(x, y);
    }
    std::array<float, 4> read(int x, int y) {
        SDL_GPUTransferBufferCreateInfo info{.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, .size = u32(hw * hh * 8)};
        auto* transfer = SDL_CreateGPUTransferBuffer(d, &info);
        need(transfer, "download buffer unavailable");
        auto* cmd = SDL_AcquireGPUCommandBuffer(d);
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
float coverage_at(Fixture& f, int x = 1, int y = 1, int channel = 0) {
    SDL_GPUTransferBufferCreateInfo info{.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
                                         .size = u32(f.hw * f.hh * f.coverage_channels * 2)};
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
    const float result = half(bytes[(y * f.hw + x) * f.coverage_channels + channel]);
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
        float expected = 1, coverage = 1, support = 1;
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
            expected = coverage = support = 0;
        } else if (name == "background") {
            std::fill(f.depth.begin(), f.depth.end(), 0);
            expected = coverage = support = 0;
        }
        const auto light = f.run();
        for (int c = 0; c < 3; ++c)
            need(std::abs(light[c] - expected) < .001f, name + ": wrong raw GI");
        need(std::abs(coverage_at(f) - coverage) < .001f, name + ": wrong coverage");
        need(std::abs(coverage_at(f, 1, 1, 1) - support) < .001f, name + ": wrong domain/readiness");
        std::cout << "GI resolve " << name << ": light " << light[0] << ", coverage " << coverage << '\n';
    }
    {
        // The receiver lies on the z=-1 probe plane. The row nearer an occluder is darker: changing only the
        // eye offset must not move interpolation into that row. The normal offset still selects free-side probes.
        Fixture f(device, 8, 8);
        f.params.previous_eye[3] = 0;
        std::vector<float> ir(32 * 32 * 4 * 4, .1f);
        for (int z = 0; z < 4; ++z)
            for (int y = 0; y < 32; ++y)
                for (int x = 0; x < 32; ++x)
                    for (int c = 0; c < 4; ++c)
                        ir[((z * 32 + y) * 32 + x) * 4 + c] = z == 3 ? .6f : .1f; // wrapped z=-1
        f.upload(2, 32, 32, 4, ir);
        for (const float normal_bias : {0.0f, .3f}) {
            f.params.probes.bias[0] = normal_bias;
            f.params.probes.bias[1] = 0;
            const float reference = f.run()[0];
            need(reference > .3f, "receiver lost its visible probe light");
            for (const float eye_bias : {.1f, .2f}) {
                f.params.probes.bias[1] = eye_bias;
                const auto light = f.run();
                std::cout << "GI receiver interpolation bias " << normal_bias << ',' << eye_bias << ": " << light[0]
                          << '\n';
                need(std::abs(light[0] - reference) < .001f, "eye bias displaced receiver interpolation");
            }
        }
        // A probe plane inside a wall must not leave its receiver black. The free-side cell still supplies the
        // light when all corners on the receiver's exact plane are excluded by probe placement.
        for (int y = 0; y < 4; ++y)
            for (int x = 0; x < 4; ++x)
                f.probe_data[((3 * 4 + y) * 4 + x) * 4 + 3] = 0;
        need(std::abs(f.run()[0] - .1f) < .001f, "excluded probe plane lost free-side lighting");
        for (int i = 0; i < 64; ++i)
            f.probe_data[i * 4 + 3] = 1;
        // The same bias remains part of the moment test. These probes see the unbiased receiver but not its
        // displaced endpoint, so disabling visibility bias along with the interpolation shift would leak light.
        std::vector<float> moments(64 * 64 * 4 * 2);
        for (size_t i = 0; i < moments.size(); i += 2) {
            moments[i] = .3f;
            moments[i + 1] = .09f;
        }
        f.upload(3, 64, 64, 4, moments);
        f.params.probes.bias[0] = f.params.probes.bias[1] = 0;
        need(f.run()[0] > .59f, "visible receiver lost its probe light");
        for (const auto bias : {Vec2f{.3f, .1f}, Vec2f{0, .4f}}) {
            f.params.probes.bias[0] = bias.x;
            f.params.probes.bias[1] = bias.y;
            need(f.run()[0] < .001f, "receiver interpolation removed biased visibility testing");
        }
    }
}

// The production placement shader must retain free nominal cells and move out through a surface's front.
void placement_contracts(Window& window) {
    gpu::GpuDevice device(window);
    gpu_ready = true;
    auto* d = device.handle();
    constexpr auto sampled = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    constexpr auto writable = sampled | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE |
                              SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_SIMULTANEOUS_READ_WRITE;
    auto distance = device.create_volume(8, 8, 8, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, sampled);
    auto normals = device.create_volume(8, 8, 8, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, sampled);
    auto probes = device.create_volume(2, 2, 2, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, writable);
    auto irradiance = device.create_volume(16, 16, 2, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, writable);
    auto moments = device.create_volume(32, 32, 2, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, writable);
    const u32 first = 1u << 23;
    auto list = device.create_buffer(SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ, &first, sizeof(first));
    SDL_GPUSamplerCreateInfo sampling{};
    sampling.min_filter = sampling.mag_filter = SDL_GPU_FILTER_NEAREST;
    sampling.address_mode_u = sampling.address_mode_v = sampling.address_mode_w =
        SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    auto* sampler = SDL_CreateGPUSampler(d, &sampling);
    const auto code = gi_test_shaders("gi_probe_place.comp.spv");
    SDL_GPUComputePipelineCreateInfo info{};
    info.code = code.data();
    info.code_size = code.size();
    info.entrypoint = "main";
    info.format = SDL_GPU_SHADERFORMAT_SPIRV;
    info.num_samplers = 2;
    info.num_readonly_storage_buffers = 1;
    info.num_readwrite_storage_textures = 3;
    info.num_uniform_buffers = 1;
    info.threadcount_x = 64;
    info.threadcount_y = info.threadcount_z = 1;
    auto* pipeline = SDL_CreateGPUComputePipeline(d, &info);
    need(sampler && pipeline, "probe placement pipeline unavailable");
    struct PlaceParams {
        float size[4]{8, 8, 8, 1}, level[4][4]{{-4, -4, -4, 1}};
        Probes probes;
        u32 count[4]{1, 0, 0, 0};
        float misc[4]{0, 7.9f, 0, 0};
    } params;
    static_assert(sizeof(PlaceParams) == 224);
    params.probes.counts[0] = params.probes.counts[1] = params.probes.counts[2] = 2;
    params.probes.level[0][3] = 4;
    const auto run = [&](int plane, bool positive, bool two_sided, bool fresh, bool blocked = false) {
        std::vector<float> distances(8 * 8 * 8);
        std::vector<u8> faces(8 * 8 * 8 * 4);
        for (int z = 0; z < 8; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    const int at = x + 8 * (y + 8 * z), world_x = x < 4 ? x : x - 8;
                    distances[at] = blocked ? 0.f : float(std::abs(world_x - plane));
                    faces[at * 4] = positive ? 255 : 0;
                    faces[at * 4 + 1] = faces[at * 4 + 2] = 128;
                    faces[at * 4 + 3] = two_sided ? 255 : 128;
                }
        upload_texture(device, distance, 8, 8, 8, distances.data(), u32(distances.size() * sizeof(float)));
        upload_texture(device, normals, 8, 8, 8, faces.data(), u32(faces.size()));
        if (fresh) {
            const std::vector<u16> zeros(2 * 2 * 2 * 4, 0), lit(16 * 16 * 2 * 4, 0x3c00), old(32 * 32 * 2 * 2, 0x3c00);
            upload_texture(device, probes, 2, 2, 2, zeros.data(), u32(zeros.size() * sizeof(u16)));
            upload_texture(device, irradiance, 16, 16, 2, lit.data(), u32(lit.size() * sizeof(u16)));
            upload_texture(device, moments, 32, 32, 2, old.data(), u32(old.size() * sizeof(u16)));
        }
        const u32 entry = fresh ? 1u << 23 : 0;
        device.upload_buffer(list, &entry, sizeof(entry));
        auto* commands = SDL_AcquireGPUCommandBuffer(d);
        const std::array<SDL_GPUStorageTextureReadWriteBinding, 3> outputs{
            SDL_GPUStorageTextureReadWriteBinding{.texture = probes.handle()},
            SDL_GPUStorageTextureReadWriteBinding{.texture = irradiance.handle()},
            SDL_GPUStorageTextureReadWriteBinding{.texture = moments.handle()}};
        auto* pass = SDL_BeginGPUComputePass(commands, outputs.data(), 3, nullptr, 0);
        need(pass, "probe placement pass unavailable");
        const std::array<SDL_GPUTextureSamplerBinding, 2> inputs{
            SDL_GPUTextureSamplerBinding{distance.handle(), sampler},
            SDL_GPUTextureSamplerBinding{normals.handle(), sampler}};
        SDL_GPUBuffer* input = list.handle();
        SDL_BindGPUComputePipeline(pass, pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, inputs.data(), 2);
        SDL_BindGPUComputeStorageBuffers(pass, 0, &input, 1);
        SDL_PushGPUComputeUniformData(commands, 0, &params, sizeof(params));
        SDL_DispatchGPUCompute(pass, 1, 1, 1);
        SDL_EndGPUComputePass(pass);
        complete(d, commands);
        std::vector<u8> bytes;
        need(device.read_volume(probes, 2, 8, bytes), "cannot read placed probe");
        std::array<u16, 4> encoded;
        std::memcpy(encoded.data(), bytes.data(), sizeof(encoded));
        return std::array<float, 4>{half(encoded[0]), half(encoded[1]), half(encoded[2]), half(encoded[3])};
    };
    const auto adjacent = run(2, false, false, true);
    need(adjacent[0] == 0 && adjacent[1] == 0 && adjacent[2] == 0 && adjacent[3] == .25f,
         "already-clear nominal probe was displaced or became ready before tracing");
    std::vector<u8> bytes;
    need(device.read_volume(irradiance, 2, 8, bytes), "cannot read placed probe history");
    u16 fresh_alpha = 1, other_alpha = 0;
    std::memcpy(&fresh_alpha, bytes.data() + ((1 + 16) * 4 + 3) * 2, 2);
    std::memcpy(&other_alpha, bytes.data() + ((9 + 16 * 9) * 4 + 3) * 2, 2);
    need(fresh_alpha == 0 && other_alpha == 0x3c00, "placing a new probe did not clear only its own history");
    const auto outward = run(0, true, false, true);
    need(outward[0] > 1 && outward[0] < 2 && outward[1] == 0 && outward[2] == 0 && outward[3] == .25f,
         "single-sided relocation crossed behind the surface instead of reaching a front empty cell");
    const auto negative = run(0, false, false, true);
    need(negative[0] < -1 && negative[0] > -2 && negative[1] == 0 && negative[2] == 0,
         "negative-facing surface did not choose its nearest front empty cell");
    const auto retained = run(2, true, false, false);
    need(retained == negative, "a kept free probe moved when geometry changed elsewhere");
    const auto both = run(0, true, true, true);
    need(both[0] < -1 && both[0] > -2, "double-sided surface lost its nearer valid side");
    const auto trapped = run(0, true, false, true, true);
    need(trapped[3] < 0, "probe with no free destination became usable");
    const std::vector<u16> inside(2 * 2 * 2 * 4, 0);
    auto marked = inside;
    marked[3] = 0xbc00;
    upload_texture(device, probes, 2, 2, 2, marked.data(), u32(marked.size() * sizeof(u16)));
    const auto still_inside = run(1, false, false, false);
    need(still_inside[3] < 0, "placement woke a probe classified inside before its rays proved it free");
    SDL_ReleaseGPUComputePipeline(d, pipeline);
    SDL_ReleaseGPUSampler(d, sampler);
    std::cout << "GI placement: clear probes retained; front, double-sided, trapped and history contracts passed\n";
}

// Exercise the production probe-ray shader without beauty shading or probe integration hiding a false hit.
void surface_hit_contracts(Window& window) {
    gpu::GpuDevice device(window);
    gpu_ready = true;
    auto* d = device.handle();
    struct TraceParams {
        float size[4]{}, level[4][4]{};
        Probes probes;
        u32 batch[4]{512, 1, 1, 0};
        float rotation[16]{}, sky[4]{}, environment[16]{}, ambient[4]{.25f, .25f, .25f, 0},
            ground[4]{.25f, .25f, .25f, 0};
        struct Portal {
            float entry[16]{}, through[16]{}, opening[4]{};
        } portals[8];
        u32 portal_count[4]{};
    } params;
    static_assert(sizeof(TraceParams) == 1552);
    constexpr auto use = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    std::vector<gpu::GpuTexture> inputs;
    for (int i = 0; i < 9; ++i) {
        if (i == 5)
            inputs.push_back(device.create_target(1, 1, SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, use));
        else if (i == 4)
            inputs.push_back(device.create_volume(2, 2, 2, SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, use));
        else
            inputs.push_back(device.create_volume(8, 8, 16,
                                                  i == 0   ? SDL_GPU_TEXTUREFORMAT_R32_FLOAT
                                                  : i == 8 ? SDL_GPU_TEXTUREFORMAT_R8_UNORM
                                                           : SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT,
                                                  use));
    }
    const u32 zero = 0;
    auto list = device.create_buffer(SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ, &zero, sizeof(zero));
    auto empty = device.create_buffer(SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ, &zero, sizeof(zero));
    auto rays = device.create_buffer(SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE, nullptr, 32);
    SDL_GPUSamplerCreateInfo sampling{};
    sampling.min_filter = sampling.mag_filter = SDL_GPU_FILTER_NEAREST;
    sampling.address_mode_u = sampling.address_mode_v = sampling.address_mode_w =
        SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    auto* sampler = SDL_CreateGPUSampler(d, &sampling);
    const auto code = gi_test_shaders("gi_probe_trace.comp.spv");
    SDL_GPUComputePipelineCreateInfo pipeline_info{};
    pipeline_info.code = code.data();
    pipeline_info.code_size = code.size();
    pipeline_info.entrypoint = "main";
    pipeline_info.format = SDL_GPU_SHADERFORMAT_SPIRV;
    pipeline_info.num_samplers = 9;
    pipeline_info.num_readonly_storage_buffers = 3;
    pipeline_info.num_readwrite_storage_buffers = 1;
    pipeline_info.num_uniform_buffers = 1;
    pipeline_info.threadcount_x = 64;
    pipeline_info.threadcount_y = pipeline_info.threadcount_z = 1;
    auto* pipeline = SDL_CreateGPUComputePipeline(d, &pipeline_info);
    need(sampler && pipeline, "probe trace pipeline unavailable");
    const auto run = [&](Vec3f first, Vec3f point, Vec3f direction, u8 mask, int levels = 1, bool two_sided = false,
                         u8 side = 128, Vec3f face = {0, 0, 1}) {
        std::vector<float> distance(8 * 8 * 16, 1), normal(8 * 8 * 16 * 4, .5f), radiance(normal.size(), 0),
            back(normal.size(), 0), probes(2 * 2 * 2 * 4, 0), blank(normal.size(), 0);
        std::vector<u8> coverage(8 * 8 * 16, 0);
        const auto index = [&](int x, int y, int z, int level = 0) {
            const auto wrap = [](int a) { return (a % 8 + 8) % 8; };
            return wrap(x + int(first.x)) + 8 * (wrap(y + int(first.y)) + 8 * (wrap(z + int(first.z)) + 8 * level));
        };
        for (int y = 0; y < 8; ++y)
            for (int z = 0; z < 8; ++z) {
                const int i = index(5, y, z, levels - 1);
                distance[i] = 0;
                coverage[i] = 255;
                normal[i * 4] = 0; // a real wall facing -x
                normal[i * 4 + 3] = two_sided ? 1 : .5f;
                radiance[i * 4 + 1] = 1;
                radiance[i * 4 + 3] = 7 * 16 - 2048; // 7/15 of green comes from lamps
            }
        const int partial = index(2, 0, 0);
        distance[partial] = 0;
        coverage[partial] = mask;
        normal[partial * 4] = face.x * .5f + .5f;
        normal[partial * 4 + 1] = face.y * .5f + .5f;
        normal[partial * 4 + 2] = face.z * .5f + .5f;
        normal[partial * 4 + 3] = two_sided ? 1 : float(side) / 255.0f;
        radiance[partial * 4] = 1;
        radiance[partial * 4 + 3] = 3 - 2048;
        for (int i = 0; i < 8 * 8 * 16; ++i) {
            back[i * 4 + 2] = 1;
            back[i * 4 + 3] = 15 * 256 - 2048;
        }
        const Vec3f at = first + point;
        probes[0] = at.x;
        probes[1] = at.y;
        probes[2] = at.z;
        probes[3] = 1;
        std::fill(std::begin(params.size), std::end(params.size), 8);
        params.size[3] = float(levels);
        for (int k = 0; k < levels; ++k) {
            params.level[k][0] = first.x;
            params.level[k][1] = first.y;
            params.level[k][2] = first.z;
            params.level[k][3] = float(1 << k);
        }
        for (int a = 0; a < 3; ++a)
            params.probes.counts[a] = 2;
        params.probes.level[0][3] = 1;
        const Vec3f way = normalize(direction);
        params.rotation[0] = way.x;
        params.rotation[1] = way.y;
        params.rotation[2] = way.z; // the single test ray's Fibonacci direction is +x
        const auto upload = [&](int i, const std::vector<float>& values) {
            upload_texture(device, inputs[i], i == 4 ? 2 : 8, i == 4 ? 2 : 8, i == 4 ? 2 : 16, values.data(),
                           u32(values.size() * sizeof(float)));
        };
        upload(0, distance);
        upload(1, blank);
        upload(2, normal);
        upload(3, radiance);
        upload(4, probes);
        upload(6, back);
        upload(7, blank);
        const std::array<float, 4> sky{};
        upload_texture(device, inputs[5], 1, 1, 1, sky.data(), sizeof(sky));
        upload_texture(device, inputs[8], 8, 8, 16, coverage.data(), u32(coverage.size()));
        auto* cmd = SDL_AcquireGPUCommandBuffer(d);
        const SDL_GPUStorageBufferReadWriteBinding output{.buffer = rays.handle()};
        auto* pass = SDL_BeginGPUComputePass(cmd, nullptr, 0, &output, 1);
        need(pass, "probe trace pass failed");
        std::vector<SDL_GPUTextureSamplerBinding> samplers;
        for (auto& input : inputs)
            samplers.push_back({input.handle(), sampler});
        const std::array<SDL_GPUBuffer*, 3> buffers{list.handle(), empty.handle(), empty.handle()};
        SDL_BindGPUComputePipeline(pass, pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, samplers.data(), u32(samplers.size()));
        SDL_BindGPUComputeStorageBuffers(pass, 0, buffers.data(), u32(buffers.size()));
        SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
        SDL_DispatchGPUCompute(pass, 1, 1, 1);
        SDL_EndGPUComputePass(pass);
        complete(d, cmd);
        std::vector<u8> bytes;
        need(device.read_buffer(rays.handle(), 0, params.batch[3] ? 32 : 16, bytes), "cannot read probe ray");
        std::array<float, 8> value{};
        std::memcpy(value.data(), bytes.data(), bytes.size());
        return value;
    };
    for (const auto first : {Vec3f{0, 0, 0}, Vec3f{-5, 0, -3}}) {
        const auto coarse = run(first, {.5f, .25f, .65f}, {1, 0, .2f}, 255);
        need(coarse[0] == 0 && coarse[1] == 0 && coarse[3] < 0, "coarse false-backface control changed");
        const auto clear = run(first, {.5f, .25f, .65f}, {1, 0, .2f}, 15);
        need(clear[1] > .99f && clear[3] > 4, "empty part of occupied voxel still blocks the bright wall");
        const auto unknown = run(first, {.5f, .25f, .65f}, {1, 0, .2f}, 0);
        need(unknown[3] < 0, "unknown coverage opened a surface");
        const auto later = run(first, {.1f, .25f, .25f}, {1, 0, .01f}, 0xaa);
        need(later[0] == 0 && std::abs(later[3] + 1.9f) < .001f, "ray lost a conservative back in its covered half");
        const auto front = run(first, {.5f, .25f, .65f}, {1, 0, -.01f}, 15);
        need(front[1] > .99f && front[3] > 4, "empty part of a front-facing voxel blocked the bright wall");
        const auto open_back = run(first, {.5f, .25f, .65f}, {1, 0, .2f}, 15, 1, true);
        need(open_back[1] > .99f && open_back[3] > 4, "empty part of a double-sided voxel blocked the bright wall");
        const auto back = run(first, {.5f, .25f, .25f}, {1, 0, .01f}, 15, 1, true);
        need(back[2] > .99f && back[3] > 0, "covered double-sided voxel lost its back's light");
        const auto unknown_front = run(first, {.5f, .25f, .65f}, {1, 0, -.01f}, 0);
        need(unknown_front[0] > .99f, "unknown coverage opened a front-facing surface");
        const auto thin = run(first, {.5f, .25f, .4f}, {1, 0, -.1f}, 15);
        need(thin[0] > .99f, "conservative thin-surface coverage leaked");
        // The lower half is covered, but both faces lie between z = 4/16 and 6/16. A ray can
        // miss them while staying in covered subcells, or cross them after entering the voxel.
        constexpr u8 depth = 1 + 4 + 16;
        const auto past = run(first, {.5f, .25f, .2f}, {1, 0, -.01f}, 15, 1, false, depth);
        need(past[0] == 0 && past[1] > .99f && past[3] > 4, "a depth miss must continue to the green wall");
        const auto crossing = run(first, {.5f, .25f, .8f}, {1, 0, -.25f}, 15, 1, false, depth);
        need(crossing[0] > .99f && crossing[3] > 0, "depth test discarded a crossing after voxel entry");
        const auto parallel = run(first, {.5f, .25f, .375f}, {1, 0, 0}, 15, 1, false, depth);
        need(parallel[0] > .99f, "a parallel ray on the upper depth bound must remain covered");
        const auto rear = run(first, {.5f, .25f, .15f}, {1, 0, .05f}, 15, 1, false, depth);
        need(rear[3] < 0, "crossing the depth interval from behind must preserve the back hit");
        // The diagonal band covers 0.7..0.8 along (z + 1 - x) / 2. At z = 0.25 the ray
        // stays below the band. At z = 0.65 it enters above it, then crosses it.
        constexpr u8 diagonal = 97 + 7;
        const Vec3f facet{-.65f, 0, .76f};
        const auto corner = run(first, {.5f, .25f, .25f}, {1, 0, 0}, 0x55, 1, false, diagonal, facet);
        need(corner[1] > .99f && corner[3] > 4, "a diagonal miss blocked the green wall");
        const auto facet_hit = run(first, {.5f, .25f, .65f}, {1, 0, 0}, 0x55, 1, false, diagonal, facet);
        need(facet_hit[0] > .99f && facet_hit[3] > 0, "a crossing of the diagonal band leaked");
        const auto blocked = run(first, {6.5f, .25f, .25f}, {-1, 0, 0}, 15);
        need(blocked[3] < 0 && blocked[2] == 0, "real one-sided backface gained light");
        const auto both = run(first, {6.5f, .25f, .25f}, {-1, 0, 0}, 15, 1, true);
        need(both[2] > .99f && both[3] > 0, "double-sided surface lost its back's light");
        if (params.batch[3]) {
            need(std::abs(past[5] - 7.f / 15) < .001f && past[4] == 0, "depth miss retained the first lamp");
            need(std::abs(clear[5] - 7.f / 15) < .001f && std::abs(thin[4] - .2f) < .001f,
                 "front lamp fractions must follow the actual hit");
            need(both[6] == 1 && both[7] == 0, "double-sided surface lost its back's lamp light");
            need(blocked[4] == 0 && blocked[5] == 0 && blocked[6] == 0, "blocked ray retained lamp light");
        }
        params.batch[3] = 1; // repeat across the wrapped grid with a second answer
    }
    const auto outer = run({}, {.5f, .25f, .65f}, {1, 0, .2f}, 15, 2);
    need(outer[1] > .99f && outer[3] > 9, "refined ray did not continue into the outer window");
    SDL_ReleaseGPUComputePipeline(d, pipeline);
    SDL_ReleaseGPUSampler(d, sampler);
    std::cout << "GI surface hits: false hits rejected; thin, back, double-sided and wrapped/coarser hits retained\n";
}

// Feed the actual contact from a dark ledge below the receiver into both horizon kernels.
// Mirroring only the depth step moves the occlusion to the opposite side of the receiver.
void contact_occlusion(Fixture& f, bool chain) {
    const auto code = gi_test_shaders(chain ? "gtao_chain.comp.spv" : "gtao.comp.spv");
    SDL_GPUComputePipelineCreateInfo info{};
    info.code = code.data();
    info.code_size = code.size();
    info.entrypoint = "main";
    info.format = SDL_GPU_SHADERFORMAT_SPIRV;
    info.num_samplers = 3;
    info.num_readwrite_storage_textures = info.num_uniform_buffers = 1;
    info.threadcount_x = info.threadcount_y = 8;
    info.threadcount_z = 1;
    SDL_ReleaseGPUComputePipeline(f.d, f.pipeline);
    f.pipeline = SDL_CreateGPUComputePipeline(f.d, &info);
    need(f.pipeline, "contact occlusion pipeline unavailable");
    auto output = f.device.create_target(f.width, f.height, SDL_GPU_TEXTUREFORMAT_R8G8_UNORM,
                                         SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    struct {
        float view[16], xy[4], zw[4], sizes[4], shape[4], detail[4];
    } params{};
    std::memcpy(&params, &f.params, 112); // identity view, orthographic projection
    params.sizes[0] = params.sizes[2];
    params.sizes[1] = params.sizes[3];
    params.shape[0] = .8f;
    params.shape[1] = params.shape[3] = 1;
    params.shape[2] = float(f.height);
    params.detail[0] = .15f;
    const auto sample = [&](bool enabled) {
        params.detail[1] = enabled ? 1.f : 0.f;
        auto* cmd = SDL_AcquireGPUCommandBuffer(f.d);
        const SDL_GPUStorageTextureReadWriteBinding target{.texture = output.handle()};
        auto* pass = SDL_BeginGPUComputePass(cmd, &target, 1, nullptr, 0);
        need(pass, "contact occlusion pass unavailable");
        const SDL_GPUTextureSamplerBinding inputs[] = {
            {f.inputs[0].handle(), f.sampler}, {f.inputs[1].handle(), f.sampler}, {f.coverage.handle(), f.sampler}};
        SDL_BindGPUComputePipeline(pass, f.pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, inputs, 3);
        SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
        SDL_DispatchGPUCompute(pass, (f.width + 7) / 8, (f.height + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
        complete(f.d, cmd);
        std::vector<u8> pixels;
        need(f.device.read_texture_region(output, f.width / 2, f.height / 2, 1, 1, 2, pixels), "AO readback");
        return pixels;
    };
    for (const int side : {-1, 1}) {
        for (int y = 0; y < f.height; ++y) {
            const float distance = (y - f.height / 2) * side > 1 ? .9f : 1.f;
            const float depth = chain ? distance : (-distance - params.zw[1]) / params.zw[0];
            std::fill_n(f.depth.begin() + y * f.width, f.width, depth);
        }
        f.upload(0, f.width, f.height, 1, f.depth);
        const auto before = sample(false), after = sample(true);
        need(before[1] < 245 && before[0] == after[0], "expected an occluder and unchanged full-radius AO");
        need(side > 0 ? after[1] > before[1] + 5 : after[1] == before[1], "AO relaxed the wrong horizon");
    }
}

void surface_reconstruction_contracts(Window& window) {
    gpu::GpuDevice device(window);
    gpu_ready = true;
    for (const std::string name : {"plane_hole",
                                   "wide_hole",
                                   "perspective",
                                   "dark_neighbours",
                                   "window_fade",
                                   "outside_window",
                                   "untraced",
                                   "normal_boundary",
                                   "depth_boundary",
                                   "disconnected",
                                   "world_bound",
                                   "legitimate_dark",
                                   "no_donor",
                                   "partial_confidence",
                                   "weak_visibility",
                                   "odd_edge",
                                   "filter_off",
                                   "filter_plane",
                                   "filter_perspective",
                                   "filter_dark",
                                   "filter_depth",
                                   "filter_normal",
                                   "filter_window",
                                   "filter_gap",
                                   "filter_radius",
                                   "filter_partial",
                                   "filter_edge_ramp",
                                   "filter_narrow_strip",
                                   "filter_contact_dark",
                                   "filter_contact_bright",
                                   "filter_contact_equal",
                                   "filter_contact_floor",
                                   "filter_contact_back",
                                   "filter_contact_off",
                                   "filter_contact_outside",
                                   "filter_contact_near",
                                   "filter_contact_near_bright",
                                   "filter_contact_limit",
                                   "filter_contact_moderate",
                                   "filter_contact_side_moderate",
                                   "filter_contact_near_moderate"}) {
        const bool filter = name.starts_with("filter_");
        const bool contact = name.starts_with("filter_contact_");
        const bool near_ledge = name.starts_with("filter_contact_near") || name == "filter_contact_limit";
        Fixture f(device, 65, 49);
        const int cx = name == "odd_edge" ? f.hw - 1 : f.hw / 2;
        const int cy = name == "odd_edge" ? f.hh - 1 : f.hh / 2;
        const int hole_radius = name == "wide_hole" ? 6 : 2;
        const auto hole = [&](int x, int y) {
            return std::abs(x - cx) <= hole_radius && std::abs(y - cy) <= hole_radius;
        };
        if (name == "perspective" || name == "filter_perspective") {
            auto camera = Camera3D::look_at({}, {0, 0, -1}, 90);
            camera.z_near = .1f;
            camera.z_far = 10;
            const auto projection = camera.projection_matrix(float(f.width) / f.height), inverse = projection.inverse();
            f.params.unproject_xy[0] = inverse.at(0, 0);
            f.params.unproject_xy[1] = inverse.at(1, 1);
            f.params.unproject_xy[2] = inverse.at(0, 3);
            f.params.unproject_xy[3] = inverse.at(1, 3);
            f.params.unproject_zw[0] = inverse.at(2, 2);
            f.params.unproject_zw[1] = inverse.at(2, 3);
            f.params.unproject_zw[2] = inverse.at(3, 2);
            f.params.unproject_zw[3] = inverse.at(3, 3);
            std::fill(f.depth.begin(), f.depth.end(), projection.apply_projective({0, 0, -1}).z);
        }
        std::vector<float> raw(f.hw * f.hh * 4), slope(raw.size(), 0), shares(f.hw * f.hh * 2, 1);
        for (int y = 0; y < f.hh; ++y) {
            for (int x = 0; x < f.hw; ++x) {
                const int i = y * f.hw + x;
                const bool missing = hole(x, y);
                raw[i * 4 + 3] = slope[i * 4 + 3] = 1;
                if (name == "filter_contact_side_moderate")
                    slope[i * 4] = .25f; // Same light on the wall, dimmer when facing along the ledge.
                for (int c = 0; c < 3; ++c)
                    raw[i * 4 + c] = missing || name == "dark_neighbours" ? 0 : .04f * (c + 1);
                if (missing || name == "no_donor")
                    shares[i * 2] = .3f;
                if (missing && name == "window_fade") {
                    shares[i * 2] = .12f;
                    shares[i * 2 + 1] = .4f;
                }
                if (missing && (name == "outside_window" || name == "untraced"))
                    shares[i * 2] = shares[i * 2 + 1] = 0;
                if (missing && name == "legitimate_dark")
                    shares[i * 2] = 1;
                if (missing && name == "partial_confidence")
                    shares[i * 2] = .92f;
                if (missing && name == "weak_visibility")
                    shares[i * 2] = .99f;
                if (filter) {
                    // A moderately dim but reliable patch, or an actual dark shadow surrounded by light.
                    shares[i * 2] = shares[i * 2 + 1] = !missing && name == "filter_window" ? 0.0f : 1.0f;
                    if (name == "filter_partial")
                        shares[i * 2] = shares[i * 2 + 1] = missing ? .4f : .7f;
                    if (missing || contact)
                        for (int c = 0; c < 3; ++c)
                            raw[i * 4 + c] = (name == "filter_dark" ? .004f : .025f) * (c + 1);
                    // Opposing colour gradients make a brightness-only adjustment insufficient. The left edge
                    // cuts off part of the footprint even though the receiver itself is well supported.
                    if (name == "filter_edge_ramp") {
                        const float delta = .001f * (x - cx);
                        raw[i * 4] = .025f + delta;
                        raw[i * 4 + 1] = 2 * (.025f - delta);
                        raw[i * 4 + 2] = 3 * .025f;
                    }
                    if (name == "filter_narrow_strip")
                        for (int c = 0; c < 3; ++c)
                            raw[i * 4 + c] = (x <= cx + 4 ? .025f : .04f) * (c + 1);
                }
                for (int dy = 0; dy < 2; ++dy) {
                    for (int dx = 0; dx < 2; ++dx) {
                        const int px = std::min(x * 2 + dx, f.width - 1), py = std::min(y * 2 + dy, f.height - 1);
                        const int pixel = py * f.width + px;
                        if (!missing && (name == "normal_boundary" || name == "filter_normal"))
                            f.normals[pixel * 2] = 1;
                        if (!missing && (name == "depth_boundary" || name == "filter_depth"))
                            f.depth[pixel] = (f.params.unproject_zw[1] + 2 * f.params.unproject_zw[3]) /
                                             (-2 * f.params.unproject_zw[2] - f.params.unproject_zw[0]);
                        const int distance = std::max(std::abs(x - cx), std::abs(y - cy));
                        if ((name == "disconnected" || name == "filter_gap") && distance >= 3 && distance <= 5)
                            f.depth[pixel] = 0;
                        if ((name == "filter_edge_ramp" && x < cx - 4) ||
                            (name == "filter_narrow_strip" && (x < cx || y != cy)))
                            f.depth[pixel] = 0;
                    }
                }
            }
        }
        constexpr auto usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
        f.inputs.push_back(device.create_target(f.hw, f.hh, SDL_GPU_TEXTUREFORMAT_R32G32_FLOAT, usage));
        f.upload(0, f.width, f.height, 1, f.depth);
        f.upload(1, f.width, f.height, 1, f.normals);
        f.upload(5, f.hw, f.hh, 1, raw);
        f.upload(6, f.hw, f.hh, 1, slope);
        f.upload(8, f.hw, f.hh, 1, shares);
        f.coverage = device.create_target(f.hw, f.hh, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, usage);
        f.coverage_channels = 4;
        SDL_ReleaseGPUComputePipeline(f.d, f.pipeline);
        f.pipeline = nullptr;
        const auto code = gi_test_shaders("gi_surface.comp.spv");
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
        f.pipeline = SDL_CreateGPUComputePipeline(f.d, &info);
        need(f.pipeline, "surface reconstruction pipeline unavailable");
        struct SurfaceParams {
            float to_world[16], xy[4], zw[4], sizes[4], repair[4], size[4], level[4][4];
        } params{};
        static_assert(sizeof(params) == 208);
        std::memcpy(&params, &f.params, 112);
        params.repair[0] = name == "world_bound" ? .01f : 2;
        params.repair[1] = .005f;
        if (filter && name != "filter_off")
            params.repair[2] = name == "filter_radius" ? .08f : name == "filter_perspective" ? .8f : .4f;
        if (contact) {
            // The centre looks at (0, 0, -1) facing +Z. An upward facing ledge below it ends 2 cells
            // from the wall. The other cases use the same receiver and probe lighting.
            params.repair[0] = 1;
            params.repair[3] = name == "filter_contact_off" ? 0 : .5f;
            constexpr int side = 16;
            params.size[0] = params.size[1] = params.size[2] = side;
            params.size[3] = 1;
            params.level[0][0] = params.level[0][1] = -8;
            params.level[0][2] = name == "filter_contact_outside" ? 0 : -16;
            params.level[0][3] = .125f;
            std::vector<float> albedo(4 * side * side * side), normal(albedo.size()), light(albedo.size());
            float radiance = 0;
            if (name.ends_with("_bright"))
                radiance = .2f;
            else if (name.ends_with("_moderate"))
                radiance = .035f;
            else if (name == "filter_contact_equal")
                radiance = .05f;
            for (int z = -8; z <= (name == "filter_contact_floor" ? -5 : -7); ++z) {
                for (int x = 0; x < side; ++x) {
                    const int i = 4 * (((z + side) * side + side - (near_ledge ? 1 : 2)) * side + x);
                    // Set the near face one cell below the receiver, or half a cell to exercise the cap.
                    const float plane = name.starts_with("filter_contact_near") ? -.5f : 0;
                    albedo[i + 3] = (128.0f + 127 * plane) / 255;
                    normal[i] = normal[i + 2] = .5f;
                    normal[i + 1] = name == "filter_contact_back" ? 0 : 1;
                    normal[i + 3] = 1;
                    for (int c = 0; c < 3; ++c)
                        light[i + c] = radiance * (c + 1);
                }
            }
            for (auto* volume : {&albedo, &normal, &light}) {
                f.inputs.push_back(
                    device.create_volume(side, side, side, SDL_GPU_TEXTUREFORMAT_R32G32B32A32_FLOAT, usage));
                f.upload(int(f.inputs.size()) - 1, side, side, side, *volume);
            }
        }
        auto* cmd = SDL_AcquireGPUCommandBuffer(f.d);
        const std::array<SDL_GPUStorageTextureReadWriteBinding, 3> targets{
            {{.texture = f.light.handle()}, {.texture = f.slope.handle()}, {.texture = f.coverage.handle()}}};
        auto* pass = SDL_BeginGPUComputePass(cmd, targets.data(), 3, nullptr, 0);
        need(pass, "surface reconstruction pass unavailable");
        const std::array<SDL_GPUTextureSamplerBinding, 8> samplers{{{f.inputs[0].handle(), f.sampler},
                                                                    {f.inputs[1].handle(), f.sampler},
                                                                    {f.inputs[5].handle(), f.sampler},
                                                                    {f.inputs[6].handle(), f.sampler},
                                                                    {f.inputs[8].handle(), f.sampler},
                                                                    {f.inputs[contact ? 9 : 2].handle(), f.sampler},
                                                                    {f.inputs[contact ? 10 : 2].handle(), f.sampler},
                                                                    {f.inputs[contact ? 11 : 2].handle(), f.sampler}}};
        SDL_BindGPUComputePipeline(pass, f.pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, samplers.data(), u32(samplers.size()));
        SDL_PushGPUComputeUniformData(cmd, 0, &params, sizeof(params));
        SDL_DispatchGPUCompute(pass, (f.hw + 7) / 8, (f.hh + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
        complete(f.d, cmd);
        const auto result = f.read(cx, cy);
        const bool repaired = name == "plane_hole" || name == "wide_hole" || name == "perspective" ||
                              name == "dark_neighbours" || name == "window_fade" || name == "odd_edge";
        for (int c = 0; c < 3; ++c) {
            const float expected = repaired && name != "dark_neighbours" ? .04f * (c + 1) : 0;
            if (filter) {
                const float channel = result[c] / (c + 1);
                if (name == "filter_plane" || name == "filter_perspective" || name == "filter_partial")
                    need(channel > .030f && channel <= .0401f, name + ": failed to reduce a local lighting dip");
                else if (name == "filter_edge_ramp")
                    need(std::abs(channel - .025f) < .0005f, "edge shifted the ramp by at least half a texel");
                else if (name == "filter_narrow_strip")
                    need(channel >= .0249f && channel <= .0401f, "one-sided filter overshot its input range");
                else if (name.ends_with("_moderate")) {
                    // The ledge returns 70% of the wall's light. Under uniform lighting the distant
                    // strip replaces about a sixth of it. A side-lit wall or a close strip keeps the fade.
                    const float loss = 1 - channel / .025f;
                    need(name == "filter_contact_moderate" ? loss > .04f && loss < .065f : std::abs(loss) < .001f,
                         name + ": unexpected shadow for a partially lit ledge");
                } else if (near_ledge) {
                    // At one cell the infinite strip covers 27.64%. At half a cell it exceeds one third.
                    const float change = (channel / .025f - 1) * (name.ends_with("_bright") ? 1 : -1);
                    need(name == "filter_contact_limit" ? std::abs(change - 1.f / 3) < .003f
                                                        : change > .24f && change < .28f,
                         name + ": wrong near-ledge view factor");
                } else if (name == "filter_contact_dark" || name == "filter_contact_bright") {
                    // For a long strip of depth 2 seen from 1.5 cells above, the diffuse view factor is
                    // (1 - 1.5 / sqrt(1.5^2 + 2^2)) / 2 = 0.20. Allow a quarter for the finite footprint.
                    const float change = (channel / .025f - 1) * (name == "filter_contact_dark" ? -1 : 1);
                    need(change >= .15f && change <= .204f, name + ": incorrect fraction of light replaced");
                } else
                    need(std::abs(channel - (name == "filter_dark" ? .004f : .025f)) < .0001f,
                         name + ": mixed incompatible lighting");
            } else if (name == "partial_confidence")
                need(result[c] > .005f && result[c] < .04f * (c + 1), name + ": missing partial donor contribution");
            else
                need(std::abs(result[c] - expected) < .001f, name + ": borrowed incorrect surface lighting");
        }
        // Neither a failed neighbour search nor a partial repair may reintroduce the unoccluded sky. Only the
        // receiver's domain/readiness share controls replacement, including when its conservative light is zero.
        const float expected_coverage = shares[(cy * f.hw + cx) * 2 + 1];
        need(std::abs(coverage_at(f, cx, cy) - expected_coverage) < .001f,
             name + ": changed window/readiness coverage");
        need(std::abs(result[3] - 1) < .001f, name + ": changed receiver depth");
        if (contact) {
            const float down = -coverage_at(f, cx, cy, 2);
            if (name == "filter_contact_near")
                need(down > 0 && down < .9f, "expected a partial horizon below the receiver");
            else if (name == "filter_contact_limit")
                need(down > .9f && down <= 1, "expected a steep, bounded horizon below the receiver");
            else
                need(down == 0, name + ": unexpected contact shadow");
        }
        if (name == "filter_contact_near") {
            contact_occlusion(f, false);
            contact_occlusion(f, true);
        }
        std::cout << "GI surface reconstruction " << name << ": light " << result[0] << ", coverage "
                  << coverage_at(f, cx, cy) << '\n';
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
    // Each shader whole, and without the features a frame may lack (gpu_shader_features.hpp).
    std::unordered_set<SDL_GPUComputePipeline*> resolve, update;
    SDL_GPUTexture* coverage = nullptr;
    std::unordered_map<SDL_GPUComputePass*, ObservedPass> passes;
    std::unordered_map<SDL_GPUCommandBuffer*, bool> active;
    std::unordered_map<SDL_GPUCommandBuffer*, bool> updating;
    std::vector<bool> keeps;
    u32 checking = 0; // the levels whose probes the last update had check their lighting history
    bool fail_resolve = false, fail_main = false, resolved_this_frame = false;
} observer;
// Whether two modules are the same shader, whichever features each is without.
bool same_shader(std::span<const u8> a, std::span<const u8> b) {
    return a.size() == b.size() && kin::gpu::shader_without(a, ~0u) == kin::gpu::shader_without(b, ~0u);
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
    // A light that changes has the probes check their histories, until every voxel is lit by it (8 renders) and each
    // probe has been visited twice since. A flicker or a small move does not, nor does a scene that stays as it is.
    const auto checks = [&](const char* what, bool expected) {
        draw(view, 1);
        need(bool(observer.checking) == expected, std::string("history check after ") + what);
        for (int i = 0; i < 16; ++i)
            draw(view, 1);
        need(observer.checking == 0, std::string("the history check must end after ") + what);
    };
    checks("a static scene", false);
    scene.lights.points.push_back({.position = {0, 1, 0}, .color = {2, 2, 2}});
    checks("a new lamp", true);
    scene.lights.points[0].color = {1.4f, 1.4f, 1.4f};
    checks("a flicker", false);
    scene.lights.points[0].color = {.4f, .4f, .4f};
    checks("a dimmed lamp", true);
    scene.lights.points[0].position.x += .1f;
    checks("a small move", false);
    scene.lights.points[0].position.x += .5f;
    checks("a move", true);
    scene.lights.points[0].radius *= .9f;
    checks("a small radius change", false);
    scene.lights.points[0].radius *= .25f;
    checks("a shorter range", true);
    scene.lights.points[0].size = .5f;
    checks("a larger bulb", true);
    scene.lights.spots.emplace_back();
    checks("a new spot", true);
    scene.lights.spots[0].outer_angle += 15;
    checks("a wider cone", true);
    scene.lights.spots[0].inner_angle -= 10;
    checks("a narrower inner cone", true);
    scene.lights.sun.direction = {1, 1, 0};
    checks("a turn of a black sun", false);
    scene.lights.sun.color = {1, 1, 1};
    checks("sunrise", true);
    scene.lights.sun.direction = {-1, 1, 0};
    checks("a turn of the sun", true);
    scene.lights.ambient = {.1f, .1f, .1f};
    checks("a darker sky", true);
    // Linked rooms keep a separate lamp estimate. Two small changes in sunlight
    // must add up even when the lamp moves far enough to trigger a check each time.
    constexpr u32 lamp_check = 1u << max_gi_levels;
    scene.portals.push_back({{{}, {}, {2, 2}}, {{2, 0, 0}, {}, {2, 2}}});
    draw(other, 1);
    const auto move_lamp = [&] {
        auto& x = scene.lights.points[0].position.x;
        x = x > 0 ? -.5f : .5f;
        draw(other, 1);
    };
    scene.lights.sun.color = {.94f, .94f, .94f};
    move_lamp();
    need(observer.checking == lamp_check, "linked lamp move checks only lamp history");
    scene.lights.sun.color = {.88f, .88f, .88f};
    move_lamp();
    need(observer.checking == 1, "lamp motion must not hide a gradual sun change");
    for (int i = 0; i < 16; ++i)
        move_lamp();
    need(observer.checking == lamp_check, "lamp motion does not prolong a sun change");
    for (int i = 0; i < 16; ++i)
        draw(other, 1);
    need(observer.checking == 0, "lamp checks end after the lamp stops");
    // Four 8x8x8 grids fit in the budget. The nearest grid's nominal share exceeds two full
    // sweeps, but a probe can only receive one update in each dispatch.
    const auto previous_gi = scene.global_illumination;
    auto& gi = scene.global_illumination;
    gi.side = gi.height = 32;
    gi.levels = 4;
    gi.area = {{-32, -32, -32}, {32, 32, 32}};
    gi.probes.rays = 16;
    gi.probes.per_render = 2048;
    other.reset_history();
    draw(other, 0);
    draw(other, 1);
    scene.lights.points[0].radius *= .25f;
    for (int tick = 0; tick < 10; ++tick) {
        draw(other, 1);
        need(r3d.debug_stats().gi_probes_updated == 2048, "unused slots should reach the other levels");
        need(observer.checking == 15 * lamp_check, "every level needs two sweeps after relighting");
    }
    draw(other, 1);
    need(observer.checking == 0, "two full sweeps finish the lamp check");
    gi = previous_gi;
    scene.portals.clear();
    scene.lights.sun.color = {1, 1, 1};
    // Nor does what moves, until something wide in two directions (two probe spacings, 1.6 m) has been at rest for 8
    // renders: a door that opened, not a pole that fell, nor what never stops.
    auto panel = r3d.create_mesh(meshes::box({2, 2, .1f})).value_or({});
    auto pole = r3d.create_mesh(meshes::box({2, .2f, .2f})).value_or({});
    need(panel && pole, "movers unavailable");
    const auto place = [&](const Mesh3D& mesh, f32 height) {
        scene.clear();
        need(scene.draw(floor, {}, {.color = colors::white}).ok() &&
                 scene.draw(mesh, Mat4f::translation({0, height, 0})).ok(),
             "mover draw failed");
    };
    place(pole, 1.0f);
    checks("the lamp cleared with the scene", true);
    for (const bool wide : {false, true}) {
        const auto& mesh = wide ? panel : pole;
        for (int i = 0; i < 20; ++i) {
            place(mesh, 1.0f + .02f * f32(i));
            draw(view, 1);
            need(observer.checking == 0, "nothing checks its history while something keeps moving");
        }
        int first = 0;
        for (int i = 2; i <= 24; ++i) { // (the render of the last move was the first)
            draw(view, 1);
            first = observer.checking && !first ? i : first;
        }
        need(first == (wide ? 8 : 0), "history check after a move began in render " + std::to_string(first));
        need(observer.checking == 0, "the history check must end after a move");
    }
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
    const std::span<const u8> made{info->code, info->code_size};
    observer.resolve.erase(pipeline), observer.update.erase(pipeline); // (an address used before)
    if (pipeline && !code.empty() && same_shader(made, code))
        observer.resolve.insert(pipeline);
    const auto update = gi_test_shaders("gi_probe_update.comp.spv");
    if (pipeline && !update.empty() && same_shader(made, update))
        observer.update.insert(pipeline);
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
    const bool selected = observer.resolve.contains(pipeline);
    observer.active[p.commands] = selected;
    observer.updating[p.commands] = observer.update.contains(pipeline);
    if (selected)
        observer.coverage = p.coverage;
    __real_SDL_BindGPUComputePipeline(pass, pipeline);
}
void SDLCALL __wrap_SDL_PushGPUComputeUniformData(SDL_GPUCommandBuffer* commands, Uint32 slot, const void* data,
                                                  Uint32 size) {
    if (observer.updating[commands] && slot == 0)
        std::memcpy(&observer.checking, static_cast<const u8*>(data) + sizeof(Probes), sizeof(u32));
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
    observer.updating[observer.passes.at(pass).commands] = false;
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
        else if (std::string(argv[1]) == "placement")
            placement_contracts(window);
        else if (std::string(argv[1]) == "surface-hits")
            surface_hit_contracts(window);
        else if (std::string(argv[1]) == "surface-reconstruction")
            surface_reconstruction_contracts(window);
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
