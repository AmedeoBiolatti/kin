#include "gpu_native_ray_resources.hpp"
#include "gpu_native_ray_scene.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"

#include <array>
#include <cmath>
#include <cstring>
#include <iostream>
#include <kin/assets/texture_file.hpp>
#include <kin/platform/app.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <string_view>

using namespace kin;
using namespace kin::gpu;
namespace {
#ifdef KIN_TEST_GI_MARKERS
struct ProbeMarkers {
    bool active = false;
    u32 light = 0, place = 0, trace = 0, update = 0, resolve = 0;
    u32 sun_allocations = 0, sun_draws = 0;
} probe_markers;
SDL_GPUTexture* observed_gi_sun = nullptr;
#endif
void need(bool ok, const std::string& why) {
    if (!ok)
        throw std::runtime_error(why + ": " + SDL_GetError());
}
void upload(GpuDevice& device, const GpuTexture& texture, u32 w, u32 h, u32 depth, const std::vector<u16>& values) {
    SDL_GPUTransferBufferCreateInfo info{.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, .size = u32(values.size() * 2)};
    auto* transfer = SDL_CreateGPUTransferBuffer(device.handle(), &info);
    need(transfer, "probe upload staging");
    auto* mapped = SDL_MapGPUTransferBuffer(device.handle(), transfer, false);
    need(mapped, "probe upload mapping");
    std::memcpy(mapped, values.data(), values.size() * 2);
    SDL_UnmapGPUTransferBuffer(device.handle(), transfer);
    auto frame = device.begin_frame();
    auto* pass = SDL_BeginGPUCopyPass(frame.command_buffer());
    SDL_GPUTextureTransferInfo source{.transfer_buffer = transfer, .pixels_per_row = w, .rows_per_layer = h};
    SDL_GPUTextureRegion target{.texture = texture.handle(), .w = w, .h = h, .d = depth};
    SDL_UploadToGPUTexture(pass, &source, &target, false);
    SDL_EndGPUCopyPass(pass);
    frame.submit();
    device.wait_idle();
    SDL_ReleaseGPUTransferBuffer(device.handle(), transfer);
}
} // namespace
#ifdef KIN_TEST_GI_MARKERS
extern "C" SDL_GPUTexture* SDLCALL __real_SDL_CreateGPUTexture(SDL_GPUDevice*, const SDL_GPUTextureCreateInfo*);
extern "C" SDL_GPUTexture* SDLCALL __wrap_SDL_CreateGPUTexture(SDL_GPUDevice* device,
                                                               const SDL_GPUTextureCreateInfo* info) {
    auto* texture = __real_SDL_CreateGPUTexture(device, info);
    if (texture && probe_markers.active && info->width == 4096 && info->height == 4096 &&
        (info->usage & SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET)) {
        observed_gi_sun = texture; // the fixture's raster sun maps are only 64 square
        ++probe_markers.sun_allocations;
    }
    return texture;
}
extern "C" SDL_GPURenderPass* SDLCALL __real_SDL_BeginGPURenderPass(SDL_GPUCommandBuffer*,
                                                                    const SDL_GPUColorTargetInfo*, Uint32,
                                                                    const SDL_GPUDepthStencilTargetInfo*);
extern "C" SDL_GPURenderPass* SDLCALL __wrap_SDL_BeginGPURenderPass(SDL_GPUCommandBuffer* commands,
                                                                    const SDL_GPUColorTargetInfo* colours, Uint32 count,
                                                                    const SDL_GPUDepthStencilTargetInfo* depth) {
    auto* pass = __real_SDL_BeginGPURenderPass(commands, colours, count, depth);
    if (pass && probe_markers.active && depth && observed_gi_sun && depth->texture == observed_gi_sun)
        ++probe_markers.sun_draws;
    return pass;
}
extern "C" void SDLCALL __real_SDL_PushGPUDebugGroup(SDL_GPUCommandBuffer*, const char*);
extern "C" void SDLCALL __wrap_SDL_PushGPUDebugGroup(SDL_GPUCommandBuffer* commands, const char* name) {
    if (probe_markers.active && name) {
        const std::string_view pass{name};
        probe_markers.light += pass == "kin3d.gi_light";
        probe_markers.place += pass == "kin3d.gi_place";
        probe_markers.trace += pass == "kin3d.gi_trace_native";
        probe_markers.update += pass == "kin3d.gi_update";
        probe_markers.resolve += pass == "kin3d.gi_resolve";
    }
    __real_SDL_PushGPUDebugGroup(commands, name);
}
#endif
void check_native_probes(App& app) {
    auto& window = app.create_window({.title = "native GI probe proof", .width = 96, .height = 96, .hidden = true});
    auto backend = std::make_unique<GpuRenderer2DBackend>(window, false, true);
    auto& device = backend->native_device();
    auto* gpu = static_cast<GpuRenderer3D*>(backend->renderer_3d());
    Renderer2D renderer(std::move(backend));
    Renderer3D raster(renderer);
    auto mesh = raster.create_mesh(meshes::plane({100, 100})).value_or({});
    need(bool(mesh), "probe plane mesh");
    const auto use = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
    auto probes = device.create_volume(2, 2, 2, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, use);
    auto irradiance = device.create_volume(16, 16, 2, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, use);
    auto moments = device.create_volume(32, 32, 2, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT, use);
    std::vector<u16> data(2 * 2 * 2 * 4, 0);
    data[3] = 0x3c00;
    upload(device, probes, 2, 2, 2, data);
    upload(device, irradiance, 16, 16, 2, std::vector<u16>(16 * 16 * 2 * 4, 0));
    upload(device, moments, 32, 32, 2, std::vector<u16>(32 * 32 * 2 * 2, 0));
    const u32 zero = 0;
    auto list = device.create_buffer(SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ, &zero, 4);
    auto rays = device.create_buffer(
        SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE, nullptr, 256);
    NativeRayProbes params;
    params.probes[0] = {2, 2, 2, 0};
    params.probes[1] = {.3f, .1f, 1, 1};
    params.probes[2] = {0, 0, 0, 1};
    params.batch = {0, 1, 16, 0};
    params.sun_direction = {0, 0, -1, 0};
    params.ambient = params.ground = {.05f, .1f, .2f, 0};
    params.tuning = {200, .002f, .001f, 0};
    const auto base_params = params;
    NativeRayScene cache(device, KIN_VK_SHADOW_SHADER);
    const auto shader = NativeRayResources::read_shader(KIN_VK_PROBE_SHADER);
    Scene3D scene;
    scene.global_illumination.emitters = GiEmitters3D::Probes;
    scene.lights.fill.color = {0, 0, 0};
    Material3D material;
    material.set_emission({.4f, .2f, .1f});
    std::string error;
    auto source = [&](float z, bool blocker = false) {
        scene.clear();
        need(bool(scene.draw(mesh, Mat4f::translation({0, 0, z}) * Mat4f::rotation_x(-90), material)),
             "probe emissive submission");
        if (blocker)
            need(bool(scene.draw(mesh, Mat4f::translation({0, 0, 1}) * Mat4f::rotation_x(-90), Material3D{})),
                 "probe occluder submission");
    };
    auto gather_with = [&](NativeRayScene& target) {
        need(target.prepare_probes(scene, shader, error, false, false, gpu), error);
        auto frame = device.begin_frame();
        need(target.record_probes(frame, rays, list, probes, irradiance, moments, params, error), error);
        frame.submit();
        std::vector<u8> bytes;
        need(device.read_buffer(rays.handle(), 0, 256, bytes), "probe ray readback");
        std::array<Vec4f, 16> result;
        std::memcpy(result.data(), bytes.data(), 256);
        return result;
    };
    auto gather = [&] { return gather_with(cache); };
    auto verify = [&](const auto& samples, float plane, bool back, bool black) {
        for (u32 i = 0; i < 16; ++i) {
            const float z = 1.f - (2.f * i + 1) / 16;
            const bool hit = (plane > 0) == (z > 0);
            const auto value = samples[i];
            need(std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z) && std::isfinite(value.w),
                 "finite GI ray answer");
            if (hit) {
                const float expected = std::abs(plane / z) * (back ? -1 : 1);
                need(std::abs(value.w - expected) < .003f, "analytic closest-hit distance/back classification");
                need(std::abs(value.x - ((back || black) ? 0 : .4f)) < .0001f &&
                         std::abs(value.y - ((back || black) ? 0 : .2f)) < .0001f &&
                         std::abs(value.z - ((back || black) ? 0 : .1f)) < .0001f,
                     "analytic emission or occluded radiance");
            } else
                need(value.w == 1e4f && std::abs(value.x - .05f) < .0001f && std::abs(value.y - .1f) < .0001f &&
                         std::abs(value.z - .2f) < .0001f,
                     "analytic sky miss");
        }
    };
    source(2);
    {
        // Nine pending instance and material ranges alone exceed this limit.
        NativeRayScene bounded(device, KIN_VK_SHADOW_SHADER,
                               {.meshes = 1, .instances = 32768, .bytes = 33ull << 20});
        need(!bounded.prepare_probes(scene, shader, error) && !error.empty() && !bounded.recordable(error) &&
                 bounded.stats().buffer_allocations == 0,
             "reject over-budget probe snapshots before allocating either native arena");
    }
    need(cache.prepare_probes(scene, shader, error), error);
    {
        auto cancelled = device.begin_frame();
        need(cache.record_probes(cancelled, rays, list, probes, irradiance, moments, params, error), error);
    }
    need(cache.stats().blas_builds == 0 && cache.stats().tlas_builds == 0, "cancelled GI build is not published");
    verify(gather(), 2, false, false);
    const auto initial = cache.stats();
    for (int i = 0; i < 12; ++i)
        verify(gather(), 2, false, false);
    auto stable = cache.stats();
    need(stable.blas_builds == 1 && stable.tlas_builds == 1 &&
             stable.buffer_allocations == initial.buffer_allocations && stable.buffer_frees == 0 &&
             stable.blas_creations == initial.blas_creations && stable.descriptor_sets == 128,
         "static native GI cache/allocations");
    // Two queued gathers must retain their own material parameters and descriptors.
    {
        auto other = device.create_buffer(
            SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE, nullptr, 256);
        auto first = device.begin_frame();
        need(cache.prepare_probes(scene, shader, error), error);
        need(cache.record_probes(first, rays, list, probes, irradiance, moments, params, error), error);
        material.set_emission({.1f, .3f, .6f});
        source(2);
        need(cache.prepare_probes(scene, shader, error), error);
        auto second = device.begin_frame();
        need(cache.record_probes(second, other, list, probes, irradiance, moments, params, error), error);
        first.submit();
        second.submit();
        for (const auto [buffer, expected] :
             {std::pair{rays.handle(), Vec3f{.4f, .2f, .1f}}, std::pair{other.handle(), Vec3f{.1f, .3f, .6f}}}) {
            std::vector<u8> bytes;
            need(device.read_buffer(buffer, 0, 16, bytes), "queued GI readback");
            Vec4f got;
            std::memcpy(&got, bytes.data(), 16);
            need(length(Vec3f{got.x, got.y, got.z} - expected) < .0002f,
                 "queued GI material snapshots remain immutable");
        }
        material.set_emission({.4f, .2f, .1f});
        source(2);
    }
    {
        auto frame = device.begin_frame();
        const auto valid = params;
        params.rotation = Mat4f::scaling({0, 0, 0});
        need(!cache.record_probes(frame, rays, list, probes, irradiance, moments, params, error),
             "singular probe rotation refused");
        params = valid;
        need(!cache.record_probes(frame, rays, rays, probes, irradiance, moments, params, error),
             "aliased probe buffers refused");
        auto* pass = SDL_BeginGPUComputePass(frame.command_buffer(), nullptr, 0, nullptr, 0);
        need(pass, "GI active pass fixture");
        need(!cache.record_probes(frame, rays, list, probes, irradiance, moments, params, error),
             "GI recording inside SDL pass refused");
        SDL_EndGPUComputePass(pass);
        need(cache.record_probes(frame, rays, list, probes, irradiance, moments, params, error),
             "refused GI admission keeps frame usable");
        frame.submit();
        device.wait_idle();
    }
    source(2, true);
    verify(gather(), 1, false, true);
    source(-2);
    verify(gather(), -2, true, false);
    material.double_sided = true;
    source(-2);
    verify(gather(), -2, false, false);
    // Independent direct-light value, then a blocker along the light ray which
    // does not intersect primary ray zero.
    material = Material3D{};
    material.color = Color::rgb(128, 255, 0);
    params.sun_direction = {.70710678f, 0, -.70710678f, 1};
    params.sun_colour = {2, 1, 3, 0};
    source(2);
    auto lit = gather();
    const float cosine = .70710678f;
    need(std::abs(lit[0].x - srgb_to_linear(128.f / 255) * 2 * cosine) < .0002f &&
             std::abs(lit[0].y - cosine) < .0002f && lit[0].z == 0,
         "analytic diffuse sun hit shading");
    const float hit_x = std::sqrt(1 - .9375f * .9375f) * 2 / .9375f;
    Material3D blocker;
    blocker.double_sided = true;
    need(bool(scene.draw(mesh,
                         Mat4f::translation({hit_x + 1, 0, 1}) * Mat4f::rotation_x(-90) *
                             Mat4f::scaling({.005f, .005f, .005f}),
                         blocker)),
         "off-primary sunlight blocker");
    auto shadow = gather();
    need(shadow[0].x == 0 && shadow[0].y == 0 && shadow[0].z == 0 && std::abs(shadow[0].w - 2 / .9375f) < .001f,
         "analytic GI-hit sun occlusion");
    params.sun_direction.w = .5f;
    auto soft = gather();
    need(std::abs(soft[0].x - lit[0].x * .5f) < .0002f && std::abs(soft[0].y - lit[0].y * .5f) < .0002f,
         "GI-hit sun shadow strength");
    // Constant previous-probe irradiance has a known diffuse bounce result.
    params.sun_colour = {0, 0, 0, 0};
    params.sun_direction = {0, 0, -1, 0};
    params.tuning.w = 1;
    params.probes[0] = {2, 2, 2, 1};
    params.probes[1] = {0, 0, 1, 1};
    params.probes[2] = {0, 0, 0, 64};
    params.probes[6] = {32, 32, 32, -1};
    for (u32 i = 0; i < 8; ++i)
        data[i * 4 + 3] = 0x3c00;
    upload(device, probes, 2, 2, 2, data);
    std::vector<u16> ir(16 * 16 * 2 * 4, 0x3400);
    for (u32 i = 0; i < 16 * 16 * 2; ++i)
        ir[i * 4 + 3] = 0x3c00;
    upload(device, irradiance, 16, 16, 2, ir);
    std::vector<u16> mo(32 * 32 * 2 * 2);
    for (u32 i = 0; i < 32 * 32 * 2; ++i) {
        mo[i * 2] = 0x5640;
        mo[i * 2 + 1] = 0x70e2;
    }
    upload(device, moments, 32, 32, 2, mo);
    source(2);
    auto bounced = gather();
    need(std::abs(bounced[3].x - srgb_to_linear(128.f / 255) * .25f) < .0002f &&
             std::abs(bounced[3].y - .25f) < .0002f && bounced[3].z == 0,
         "analytic previous-probe bounce feedback");
    {
        // A distinct second feedback tile separates emission and sky bounces from sunlight.
        auto wide = device.create_volume(32, 16, 2, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, use);
        std::vector<u16> tiles(32 * 16 * 2 * 4);
        for (u32 i = 0; i < tiles.size(); ++i)
            tiles[i] = i % 4 == 3 ? 0x3c00 : ((i / 4) % 32 < 16 ? 0x3400 : 0x3000);
        upload(device, wide, 32, 16, 2, tiles);
        auto dual = device.create_buffer(
            SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE, nullptr, 512);
        material.set_emission({0, .5f, 0});
        params.sun_colour.y = 1;
        source(2);
        need(cache.prepare_probes(scene, shader, error, false, false, gpu), error);
        auto frame = device.begin_frame();
        need(!cache.record_probes(frame, rays, list, probes, wide, moments, params, error),
             "split gather refuses a single answer buffer");
        need(cache.record_probes(frame, dual, list, probes, wide, moments, params, error), error);
        frame.submit();
        std::vector<u8> bytes;
        need(device.read_buffer(dual.handle(), 0, 512, bytes), "split ray readback");
        std::array<Vec4f, 32> answers;
        std::memcpy(answers.data(), bytes.data(), 512);
        need(std::abs(answers[3].y - 1.75f) < .0002f && std::abs(answers[19].y - .625f) < .0002f &&
                 answers[3].w == bounced[3].w,
             "combined and non-solar answers include emission and distinct previous bounces");
        need(answers[15].w == 1e4f && std::abs(answers[15].y - .1f) < .0001f && answers[31].y == answers[15].y,
             "sky miss contributes to both answers");
        material.set_emission({0, 0, 0});
        params.sun_colour.y = 0;
        source(2);
    }
    params.probes[1].z = .5f;
    const auto reduced = gather();
    need(std::abs(reduced[3].x - bounced[3].x * .5f) < .0002f && std::abs(reduced[3].y - bounced[3].y * .5f) < .0002f,
         "native GI feedback respects probe intensity");
    // Count issued queries independently of the scheduler's requested slots. Keep the normal shader's output.
    {
        params = base_params;
        material = Material3D{};
        material.set_emission({.4f, .2f, .1f});
        source(2);
        std::fill(data.begin(), data.end(), 0);
        data[3] = 0x3c00;
        upload(device, probes, 2, 2, 2, data);
        const auto normal = gather();
        const auto counted_shader = NativeRayResources::read_shader(KIN_VK_PROBE_COUNTED_SHADER);
        auto log = std::make_shared<NativeProbeQueryLog>();
        auto prepare_counted = [&] { need(cache.prepare_probes(scene, counted_shader, error, true), error); };
        auto drain = [&](u64 source_render) {
            cache.collect_probe_queries();
            std::array<NativeGiQuerySample3D, 9> samples;
            need(log->take(samples) == 1 && samples[0].source_render == source_render && !log->dropped,
                 "query completion has exact source render");
            cache.collect_probe_queries();
            need(log->count == 0, "query completion is published once");
            return samples[0].queries;
        };
        auto counted = [&](u64 source_render) {
            prepare_counted();
            auto frame = device.begin_frame();
            need(cache.record_probes(frame, rays, list, probes, irradiance, moments, params, error, {}, log,
                                     source_render),
                 error);
            need(log->count == 0, "unsubmitted dispatch has no query completion");
            frame.submit();
            std::vector<u8> bytes;
            need(device.read_buffer(rays.handle(), 0, 256, bytes), "counted probe ray readback");
            return std::pair{bytes, drain(source_render)};
        };
        prepare_counted();
        {
            auto cancelled = device.begin_frame();
            need(cache.record_probes(cancelled, rays, list, probes, irradiance, moments, params, error, {}, log, 99),
                 error);
            cache.collect_probe_queries();
            need(log->count == 0, "recorded query counts are unavailable before submission");
        }
        cache.collect_probe_queries();
        need(log->count == 0, "cancelled dispatch publishes no query counts");
        auto [bytes, q] = counted(100);
        need(std::memcmp(bytes.data(), normal.data(), bytes.size()) == 0,
             "counted and normal gather are bit identical");
        need(q.scheduled_probes == 1 && q.scheduled_slots == 16 && q.active_probes == 1 && q.primary_queries == 16 &&
                 q.misses == 8 && q.front_hits == 8 && q.back_hits == 0 && q.secondary_sun_queries == 0 &&
                 q.sleeping_probes == 0 && q.inside_probes == 0 && q.invalid_probes == 0 && q.invalid_hits == 0,
             "analytic active, miss and front-hit query counts");
        source(-2);
        q = counted(101).second;
        need(q.back_hits == 8 && q.front_hits == 0 && q.double_sided_back_hits == 0 && q.primary_queries == 16 &&
                 q.secondary_sun_queries == 0,
             "one-sided back hits do not issue sun queries");
        material.double_sided = true;
        params.sun_direction = {0, 0, 1, 1};
        params.sun_colour = {1, 1, 1, 0};
        source(-2);
        q = counted(102).second;
        need(q.back_hits == 8 && q.double_sided_back_hits == 8 && q.secondary_sun_queries == 8,
             "double-sided back hits flip the shading normal and issue sun queries");
        params.sun_direction.w = 0;
        q = counted(103).second;
        need(q.secondary_sun_queries == 8, "zero shadow strength still counts the sun queries actually issued");
        material.double_sided = false;
        params.sun_direction = {0, 0, -1, 1};
        source(2);
        // Four scheduled probes: active, inside (still traces), sleeping and invalid list index.
        data[7] = 0xbc00;
        upload(device, probes, 2, 2, 2, data);
        const std::array<u32, 4> ids{0, 1, 2, 8};
        auto batch_list = device.create_buffer(SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ, ids.data(), sizeof(ids));
        auto batch_rays = device.create_buffer(
            SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE, nullptr, 1024);
        params.batch[1] = 4;
        // Tilt the rays enough to make azimuth visible in the distances to the
        // plane, while keeping the same eight front hits for each probe.
        params.rotation = Mat4f::rotation_y(2);
        prepare_counted();
        {
            auto frame = device.begin_frame();
            need(cache.record_probes(frame, batch_rays, batch_list, probes, irradiance, moments, params, error, {}, log,
                                     104),
                 error);
            frame.submit();
            device.wait_idle();
        }
        q = drain(104);
        need(q.scheduled_probes == 4 && q.scheduled_slots == 64 && q.sleeping_probes == 1 && q.inside_probes == 1 &&
                 q.active_probes == 1 && q.invalid_probes == 1 && q.primary_queries == 32 && q.misses == 16 &&
                 q.front_hits == 16 && q.back_hits == 0 && q.secondary_sun_queries == 16 && q.invalid_hits == 0,
             "mixed probe-entry states conserve scheduled slots and actual queries");
        std::array<Vec4f, 32> hits;
        need(device.read_buffer(batch_rays.handle(), 0, sizeof(hits), bytes), "neighbouring probe ray readback");
        std::memcpy(hits.data(), bytes.data(), sizeof(hits));
        float difference = 0;
        for (u32 i = 0; i < 8; ++i) {
            const float a = hits[i].w, b = hits[16 + i].w;
            need(a >= 2 && b >= 2 && a < 50 && b < 50, "both neighbouring probes see the plane");
            difference += std::abs(a - b);
        }
        need(difference > .1f, "neighbouring probes sample different directions in the same batch");
        params.rotation = base_params.rotation;
        params.batch[1] = 1;
        // Concurrent recordings have independent device counters, immutable params and source labels.
        prepare_counted();
        auto first = device.begin_frame();
        need(cache.record_probes(first, rays, list, probes, irradiance, moments, params, error, {}, log, 105), error);
        params.sun_colour = {};
        prepare_counted();
        auto second = device.begin_frame();
        need(cache.record_probes(second, batch_rays, list, probes, irradiance, moments, params, error, {}, log, 106),
             error);
        first.submit();
        second.submit();
        device.wait_idle();
        cache.collect_probe_queries();
        std::array<NativeGiQuerySample3D, 9> samples;
        need(log->take(samples) == 2 && samples[0].source_render == 105 && samples[1].source_render == 106 &&
                 samples[0].queries.secondary_sun_queries == 8 && samples[1].queries.secondary_sun_queries == 0,
             "queued counted gathers retain independent results");
        // Completed samples are bounded even when a consumer stops draining.
        for (u32 i = 0; i < 10; ++i) {
            prepare_counted();
            auto frame = device.begin_frame();
            need(cache.record_probes(frame, rays, list, probes, irradiance, moments, params, error, {}, log, 200 + i),
                 error);
            frame.submit();
            device.wait_idle();
            cache.collect_probe_queries();
        }
        need(log->count == 9 && log->dropped == 1 && log->take(samples) == 9 && samples[8].source_render == 208,
             "query sink bounds storage and reports overflow");
        params = base_params;
        need(cache.prepare_probes(scene, shader, error), error);
        const auto counted_stats = cache.stats();
        need(counted_stats.buffer_allocations == initial.buffer_allocations && counted_stats.buffer_frees == 0 &&
                 counted_stats.blas_builds == 1 && counted_stats.descriptor_sets == 192,
             "query-mode toggles reuse native arenas and acceleration structures");
    }
    if (SDL_GetBooleanProperty(SDL_GetGPUDeviceProperties(device.handle()), "kin.vulkan.rt.maps", false)) {
        need(renderer.set_color_space(ColorSpace::Linear), "sRGB colour texture setup");
        const u8 cells[] = {255, 0, 0, 255, 0, 255, 0, 0};
        const auto texture = renderer.create_texture_from_rgba(cells, {2, 1});
        renderer.set_scale_mode(texture, ScaleMode::Nearest);
        material = {.emissive = 1, .texture = texture};
        material.wrap_u = Wrap3D::Repeat;
        source(2);
        const auto across = gather();
        need(across[0].y == 1 && across[1].x == 1, "barycentric UVs cross the middle of the plane");
        material.uv_scale = {0, 0};
        scene.global_illumination.probes.native_adaptive_history = true;
        material.uv_offset = {1.25f, .5f};
        source(2);
        auto hit = gather()[0];
        need(hit.x == 1 && hit.y == 0 && hit.z == 0, "wrapped red base-relative emission");
        {
            // The first instance of the plane has no texture. A later one still needs its hit attributes.
            constexpr u64 limit = 256ull << 20;
            NativeRayScene fitted(device, KIN_VK_SHADOW_SHADER, {.meshes = 2, .instances = 3, .bytes = limit});
            const auto dense = raster.create_mesh(meshes::plane({100, 100}, 17)).value_or({});
            auto plane = [&](const Mesh3D& shape, float z, const Material3D& surface) {
                need(bool(scene.draw(shape, Mat4f::translation({0, 0, z}) * Mat4f::rotation_x(-90), surface)),
                     "shared probe plane");
            };
            Material3D blue;
            blue.set_emission({0, 0, 1});
            scene.clear();
            plane(mesh, 6, {});
            plane(dense, 4, blue);
            plane(mesh, 2, material);
            const auto red = gather_with(fitted)[0];
            const auto first = fitted.stats();
            need(red.x == 1 && red.z == 0 && first.native_bytes < limit && first.blas_builds == 2 &&
                     first.cached_meshes == 2 && first.instances == 3, "size the arena for unique mapped geometry");
            scene.clear();
            plane(dense, 1, blue);
            plane(mesh, 2, material);
            const auto closer = gather_with(fitted)[0];
            const auto next = fitted.stats();
            need(closer.x == 0 && closer.z == 1 && next.blas_builds == first.blas_builds &&
                     next.tlas_builds == first.tlas_builds + 1 && next.buffer_allocations == first.buffer_allocations &&
                     next.native_bytes == first.native_bytes, "draw reordering reuses the fitted mesh structures");
            source(2);
            need(gather_with(fitted)[0].x == 1 && fitted.stats().cached_meshes == 1,
                 "removing the first draw preserves the remaining mesh and material");
        }
        const auto warm = cache.stats();
        material.uv_offset.x = .75f;
        source(2);
        hit = gather()[0];
        need(hit.x == 0 && hit.y == 1, "opaque surface samples RGB independently of alpha");
        need(cache.stats().emission_change == 1, "base-relative emission follows UV edits");
        gather();
        need(cache.stats().emission_change == 0, "unchanged emitter does not repeat the transition");
        material.texture_samplers[0] = TextureSampler3D{.mip = MipFilter3D::None};
        material.uv_offset.x = .5f;
        source(2);
        hit = gather()[0];
        need(std::abs(hit.x - .5f) < .01f && std::abs(hit.y - .5f) < .01f, "bilinear base map");
        material.texture_samplers[0].reset();
        material.uv_offset.x = .25f;
        const u8 blue[] = {0, 0, 255, 255};
        material.emissive_texture = renderer.create_texture_from_rgba(blue, {1, 1});
        material.set_emission({1, 1, .25f}, 2);
        source(2);
        hit = gather()[0];
        need(hit.x == 0 && hit.y == 0 && hit.z == .5f, "separate emission colour and map");
        need(cache.stats().blas_builds == warm.blas_builds && cache.stats().tlas_builds == warm.tlas_builds,
             "map and sampler edits reuse both acceleration structures");
        material.blend = Blend3D::Mask;
        material.uv_offset.x = .75f;
        source(2);
        need(gather()[0].w == 1e4f, "cutout primary sees the sky");
        const auto masked = cache.stats();
        need(renderer.update_texture(material.emissive_texture, {0, 0}, {1, 1}, blue), "emissive texture update");
        gather();
        need(cache.stats().emission_change == 1, "texture version triggers emission response");
        material.uv_offset.x = .25f;
        source(2);
        need(std::abs(gather()[0].w - 2 / .9375f) < .001f, "cutout primary sees the plane");
        need(renderer.update_texture(texture, {0, 0}, {2, 1}, cells), "base texture update");
        const u8 hole[] = {255, 255, 255, 0};
        need(renderer.update_texture(texture, {0, 0}, {1, 1}, hole), "punch hole in current backing");
        need(gather()[0].w == 1e4f && cache.stats().tlas_builds == masked.tlas_builds,
             "updated mask is visible without a TLAS rebuild");
        need(cache.stats().emission_change == 0, "independent emission ignores base map edits");
        const auto ambient = scene.lights.ambient;
        scene.lights.ambient = {0, 0, 0};
        const auto prepare_lamp = [&](float strength) {
            material.emissive = strength;
            source(2);
            need(cache.prepare_probes(scene, shader, error, false, false, gpu), error);
            return cache.stats();
        };
        const auto lit_lamp = prepare_lamp(2);
        const auto muted = prepare_lamp(0);
        need(muted.emission_reference == -lit_lamp.emission_reference && muted.emission_change == 0 &&
                 muted.probe_revision != lit_lamp.probe_revision, "switch-off retains transport and wakes the grid");
        need(prepare_lamp(0).probe_revision == muted.probe_revision, "muted state stays settled");
        const auto restored = prepare_lamp(2);
        need(restored.emission_reference == lit_lamp.emission_reference && restored.emission_change == 0 &&
                 restored.probe_revision != muted.probe_revision, "restore the matching emission history");
        prepare_lamp(0);
        const auto replacement = prepare_lamp(1);
        need(replacement.emission_reference != lit_lamp.emission_reference && replacement.emission_change == .5f,
             "a different brightness invalidates the muted history");
        scene.lights.ambient = {.1f, 0, 0};
        prepare_lamp(1);
        const auto with_sky = prepare_lamp(0);
        need(with_sky.emission_reference > 0 && with_sky.emission_change == 1, "preserve ambient on lamp changes");
        using Group = Material3D::EmissionGroup;
        const auto banks = [&](float a, float b, Group second = Group::B) {
            material.native_emission_group = Group::A;
            material.emissive = a;
            source(2);
            auto other = material;
            other.native_emission_group = second;
            other.emissive = b;
            need(bool(scene.draw(mesh, Mat4f::translation({0, 0, 4}) * Mat4f::rotation_x(-90), other)), "second bank");
            need(cache.prepare_probes(scene, shader, error, false, false, gpu), error);
            return cache.stats();
        };
        const auto both = banks(1, 2);
        const auto only_b = banks(0, 2);
        const auto only_a = banks(1, 0);
        const auto neither = banks(0, 0);
        const auto again = banks(1, 2);
        const Vec3f unit{1, 1, 1};
        need(both.emission_groups && only_b.emission_scale[0].xyz() == Vec3f{} &&
                 only_b.emission_scale[1].xyz() == unit && only_a.emission_scale[0].xyz() == unit &&
                 only_a.emission_scale[1].xyz() == Vec3f{} && neither.emission_scale[0].xyz() == Vec3f{} &&
                 neither.emission_scale[1].xyz() == Vec3f{} && again.emission_scale == both.emission_scale,
             "independent banks share a stable material snapshot under ambient light");
        need(only_a.probe_revision == only_b.probe_revision && only_a.emission_change == 0 &&
                 only_b.emission_change == 0 && neither.emission_change == 0 && again.emission_change == 0,
             "gain edits preserve settled probes and steady light");
        banks(0, 2);
        material.emission_color = {.5f, 0, .5f};
        const auto tinted = banks(.5f, 3);
        need(tinted.emission_scale[0].xyz() == Vec3f{.25f, 0, 1} &&
                 tinted.emission_scale[1].xyz() == Vec3f{.75f, 0, 3} &&
                 tinted.probe_revision == both.probe_revision, "dim, brighten and tint from the lit reference");
        material.emission_color = {1, 1, .25f};
        need(banks(1, 2).emission_scale == both.emission_scale, "zero channels can return without drift");
        const auto shared = banks(1, 2, Group::A);
        const auto dimmed = banks(.25f, .5f, Group::A);
        need(dimmed.emission_scale[0].xyz() == Vec3f{.25f, .25f, .25f} &&
                 dimmed.probe_revision == shared.probe_revision, "different lamps share proportional gains");
        const auto subset = banks(0, 2, Group::A);
        need(subset.emission_scale[0].xyz() == unit && subset.emission_change == 1 &&
                 subset.emission_reference != shared.emission_reference, "partial edits retire scaled samples");
        const auto cold = banks(1, 2, Group::A);
        need(cold.probe_revision != subset.probe_revision && cold.emission_change == 1,
             "a previously dark emitter needs its own samples");
        banks(0, 0, Group::A);
        material.uv_offset.x += .1f;
        const auto remapped = banks(0, 0, Group::A);
        need(remapped.emission_reference != cold.emission_reference && remapped.emission_scale[0].xyz() == unit,
             "UV changes cannot revive the hidden group");
        scene.lights.ambient = ambient;
        scene.global_illumination.probes.native_adaptive_history = false;
        material = {};
        params.sun_direction = {.70710678f, 0, -.70710678f, 1};
        params.sun_colour = {1, 1, 1, 0};
        source(2);
        blocker.blend = Blend3D::Mask;
        blocker.texture = texture;
        blocker.uv_scale = {0, 0};
        blocker.uv_offset = {.25f, .5f};
        need(bool(scene.draw(mesh, Mat4f::translation({hit_x + 1, 0, 1}) * Mat4f::rotation_x(-90) *
                                       Mat4f::scaling({.005f, .005f, .005f}), blocker)), "cutout sun blocker");
        need(std::abs(gather()[0].x - cosine) < .001f, "secondary sun ray crosses a hole");
        need(renderer.update_texture(texture, {0, 0}, {2, 1}, cells), "restore opaque texel");
        need(gather()[0].x == 0, "opaque texel blocks the secondary sun ray");
        params = base_params;
        // Mip chains stop when the shorter side reaches one. The 2x2 checker
        // has one predictable linear-light mip, unlike the 2x1 coverage strip.
        const u8 checker[] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 255, 0, 0, 255};
        const auto minified = renderer.create_texture_from_rgba(checker, {2, 2});
        renderer.set_scale_mode(minified, ScaleMode::Mipmapped);
        material = {.emissive = 1, .texture = minified};
        material.uv_scale = {4096, 4096};
        source(2);
        hit = gather()[0];
        need(std::abs(hit.x - .5f) < .02f && std::abs(hit.y - .5f) < .02f, "minified map selects the mip");
        need(renderer.set_color_space(ColorSpace::Gamma), "restore colour texture setup");
        // The gamma pipeline views sRGB BC1 as UNORM. Endpoint 0 is red 16/31.
        CompressedImage bc1{.format = TextureFormat::Bc1RgbaSrgb, .size = {4, 4}};
        bc1.levels.push_back({{4, 4}, {0, 0x80, 0, 0, 0, 0, 0, 0}});
        if (auto compressed = renderer.create_texture_compressed(bc1)) {
            material = {.emissive = 1, .texture = compressed};
            source(2);
            hit = gather()[0];
            need(std::abs(hit.x - .23f) < .01f && hit.y == 0 && hit.z == 0, "BC1 colour decoded once");
        }
        // The base level covers the plane. The two coarsest mips are transparent.
        CompressedImage bc3{.format = TextureFormat::Bc3RgbaUnorm, .size = {4, 4}};
        for (int side : {4, 2, 1}) {
            std::vector<u8> block(16);
            block[0] = side == 4 ? 255 : 0;
            bc3.levels.push_back({{side, side}, block});
        }
        if (auto leaves = renderer.create_texture_compressed(bc3)) {
            const auto leaf = raster.create_mesh(meshes::plane({.25f, .25f})).value_or({});
            Material3D cutout;
            cutout.blend = Blend3D::Mask;
            cutout.texture = leaves;
            cutout.alpha_cutoff = .5f;
            cutout.texture_samplers[0] = TextureSampler3D{};
            material = {};
            material.set_emission({0, 0, 1});
            const auto through = [&](float z, float scale = 1.f) {
                source(4);
                const auto transform = Mat4f::translation({hit_x * z * .5f, 0, z}) * Mat4f::rotation_x(-90) *
                                       Mat4f::scaling({scale, 1, scale});
                need(bool(scene.draw(leaf, transform, cutout)), "BC3 cutout in front of emitter");
                return gather()[0];
            };
            need(through(.15f).w < .2f, "near cutout keeps full resolution coverage");
            const auto far = through(2);
            need(far.z == 1 && std::abs(far.w - 4 / .9375f) < .001f, "far cutout reveals the next opaque hit");
            const auto builds = cache.stats().tlas_builds;
            cutout.texture_samplers[0]->mip = MipFilter3D::None;
            need(through(2).w < 3, "disabled mip filtering keeps the distant blocker");
            cutout.texture_samplers[0]->mip = MipFilter3D::Linear;
            cutout.uv_scale = {.01f, .01f};
            need(through(2).w < 3 && cache.stats().tlas_builds == builds, "low UV density restores distant coverage");
            cutout.uv_scale = {1, 1};
            need(through(2, 32).w < 3, "world transform changes the cutout footprint");

            material = {};
            params.sun_direction = {.70710678f, 0, -.70710678f, 1};
            params.sun_colour = {1, 1, 1, 0};
            cutout.double_sided = true;
            const auto sunlight = [&](MipFilter3D filter) {
                source(2);
                cutout.texture_samplers[0]->mip = filter;
                const auto transform = Mat4f::translation({hit_x + 1, 0, 1}) * Mat4f::rotation_x(-90);
                need(bool(scene.draw(leaf, transform, cutout)), "BC3 sun blocker");
                return gather()[0].x;
            };
            need(sunlight(MipFilter3D::None) == 0 && std::abs(sunlight(MipFilter3D::Linear) - cosine) < .001f,
                 "secondary rays respect the selected cutout mip");
            params = base_params;
            // Between the 4x4 and 2x2 levels, nearest can keep a leaf that
            // trilinear filtering has already made transparent.
            bc3.levels.front().bytes[0] = 132;
            cutout.texture = renderer.create_texture_compressed(bc3);
            cutout.texture_samplers[0]->mip = MipFilter3D::Linear;
            need(through(.35f).w > 4, "filtered cutout reveals the emitter");
            cutout.texture_samplers[0]->mip = MipFilter3D::Nearest;
            need(through(.35f).w < .4f, "nearest mip retains coverage before the halfway point");
            // In BC3's six-alpha palette, selector 7 is opaque even with zero endpoints.
            // Sample the final texel of the 4x4 block, in the high selector bits.
            bc3.levels.front().bytes[0] = 0;
            bc3.levels.front().bytes[7] = 7 << 5;
            cutout.texture = renderer.create_texture_compressed(bc3);
            cutout.texture_samplers[0]->mip = MipFilter3D::Linear;
            cutout.uv_offset = {.375f, .375f};
            need(through(.35f).w < .4f, "opaque BC3 selector keeps the partially filtered leaf");
            cutout.uv_offset = {};
            bc3.levels.back().bytes[2] = 7;
            cutout.texture = renderer.create_texture_compressed(bc3);
            need(through(2).w < 3, "opaque BC3 selector in the last mip prevents distance culling");
        }
        std::cout << "PASS native GI material sampling, emission, primary and secondary masks, texture updates\n";
    }
    material = {};
    material.blend = Blend3D::Mask;
    source(2);
    need(!cache.prepare_probes(scene, shader, error) && !error.empty(), "a cutout without a base map is refused");
    cache.clear();
    device.wait_idle();
    need(cache.stats().native_bytes == 0 && cache.stats().buffer_frees == cache.stats().buffer_allocations,
         "GI native memory released");
    // Stock integration uses the same probe update/resolve, and unsupported
    // lighting must select the exact ordinary voxel result from a fresh history.
    Scene3D stock;
    stock.camera = Camera3D::look_at({0, 2, 6}, {0, 0, 0}, 50);
    stock.lights.fill.color = {0, 0, 0};
    stock.lights.sun.color = {0, 0, 0};
    stock.lights.ambient = {.1f, .1f, .1f};
    stock.lights.shadow_area = {{-3, -1, -3}, {3, 3, 3}};
    stock.global_illumination.enabled = true;
    stock.global_illumination.area = {{-2, -1, -2}, {2, 3, 2}};
    stock.global_illumination.cell = .25f;
    stock.global_illumination.levels = 1;
    stock.global_illumination.side = stock.global_illumination.height = 32;
    stock.global_illumination.emitters = GiEmitters3D::Probes;
    stock.global_illumination.probes.rays = 16;
    stock.global_illumination.probes.per_render = 512;
    auto cube = raster.create_mesh(meshes::box({1, 1, 1})).value_or({});
    Material3D glow;
    glow.set_emission({.2f, .1f, .05f});
    need(bool(stock.draw(cube, Mat4f::identity(), glow)), "stock GI test geometry");
    auto picture = [&](bool native, bool supported = true) {
        const bool admitted = native && supported && stock.lights.points.empty();
        stock.global_illumination.probes.native_ray_query = native;
        auto view = raster.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
        for (int i = 0; i < 12; ++i) {
            need(bool(raster.render(view, stock)), "stock GI render");
            const auto& s = raster.debug_stats();
            if (admitted && i == 1)
                need(s.ray_gi_blas_builds == 1 && s.ray_gi_tlas_builds == 1,
                     "initial voxel allocation preserves the prepared native scene");
            need(s.ray_gi_counting_active == (admitted && stock.debug.native_gi_query_counts),
                 "stock GI uses counted gather only when requested and admitted");
            need(stock.debug.native_gi_query_counts || s.ray_gi_query_count == 0,
                 "default-off view has no query completion sink");
            renderer.present();
        }
        const auto& stats = raster.debug_stats();
        need(stats.gi_resolved && stats.gi_lit, "stock GI probe resolve");
        if (admitted)
            need(stats.ray_gi_active && stats.ray_gi_fallback.empty(), "stock RT GI admitted");
        if (native && !admitted)
            need(!stats.ray_gi_active && !stats.ray_gi_fallback.empty(),
                 "unsupported native GI selects voxel fallback");
        auto target = renderer.create_render_target({64, 64});
        std::vector<u8> pixels;
        Vec2i actual;
        {
            auto scope = renderer.scoped_render_target(target);
            renderer.clear(colors::black);
            renderer.draw_texture(view.texture(), {0, 0, 64, 64});
            need(renderer.read_rgba({0, 0, 64, 64}, pixels, actual), "stock GI capture");
        }
        renderer.present();
        return pixels;
    };
    const auto native_picture = picture(true);
    stock.portals.push_back({{.position = {-1, 0, 0}, .size = {1, 2}}, {.position = {1, 0, 0}, .size = {1, 2}}});
    const auto linked = picture(false);
    need(picture(true, false) == linked, "linked portal fallback preserves voxel GI pixels");
    stock.clear();
    auto glass = glow;
    glass.blend = Blend3D::Alpha;
    glass.color.a = 120;
    need(bool(stock.draw(cube, Mat4f::identity(), glass)), "submit blended surface");
    const auto blended = picture(false);
    need(picture(true, false) == blended, "blended surface falls back to the same voxel pixels");
    stock.clear();
    need(bool(stock.draw(cube, Mat4f::identity(), glow)), "restore opaque surface");
    stock.debug.native_gi_query_counts = true;
    need(picture(true) == native_picture, "stock counted gather preserves update/resolve pixels");
    auto counted_a = raster.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
    auto counted_b = raster.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
    for (auto* view : {&counted_a, &counted_b}) {
        need(bool(raster.render(*view, stock)), "independent counted view render");
        need(raster.debug_stats().ray_gi_counting_active && raster.debug_stats().ray_gi_query_count == 0 &&
                 raster.debug_stats().device_waits == 0,
             "counted gather does not wait for its own result");
    }
    renderer.present();
    device.wait_idle();
    stock.debug.native_gi_query_counts = false;
    stock.lights.points.push_back({.position = {0, 2, 1}, .color = {.3f, .2f, .1f}, .radius = 5});
    for (auto* view : {&counted_a, &counted_b}) {
        need(bool(raster.render(*view, stock)), "counted view transitions to fallback");
        const auto& s = raster.debug_stats();
        need(!s.ray_gi_active && !s.ray_gi_counting_active && s.ray_gi_query_count == 1 &&
                 s.ray_gi_queries[0].source_render == 1 && s.ray_gi_queries[0].queries.scheduled_slots > 0 &&
                 !s.ray_gi_query_dropped && s.device_waits == 0,
             "late completions retain per-view source labels across flag/backend changes");
    }
    renderer.present();
    const auto baseline = picture(false);
    need(picture(true) == baseline, "native GI unsupported lighting preserves voxel pixels");

    // Replace a cache while its counted commands still belong to an unsubmitted SDL frame.
    auto replaced = raster.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
    stock.lights.points.clear();
    stock.debug.native_gi_query_counts = true;
    need(bool(raster.render(replaced, stock)), "counted render before cache replacement");
    stock.debug.native_gi_query_counts = false;
    stock.global_illumination.probes.native_ray_query = false;
    need(bool(raster.render(replaced, stock)) && raster.debug_stats().ray_gi_query_count == 0,
         "unsubmitted replacement has no completed query sample");
    renderer.present();
    device.wait_idle();
    need(bool(raster.render(replaced, stock)), "drain after counted cache destruction");
    need(raster.debug_stats().ray_gi_query_count == 1 && raster.debug_stats().ray_gi_queries[0].source_render == 1,
         "in-flight completion survives cache destruction");
    renderer.present();
    stock.global_illumination.probes.native_ray_query = true;

    // Exercise the same live view through skipped lighting, fallback and debug consumers. A black emissive
    // surface has no reflected bounce, so its voxel-radiance debug image has an independent fresh-view reference.
    stock.lights.points.clear();
    stock.lights.sun = {.direction = {1, 2, 1}, .color = {2, 1.5f, 1}};
    stock.lights.shadow_resolution = 64;
    stock.debug.gpu_pass_markers = true;
    glow.color = colors::black;
    glow.set_emission({.25f, .125f, .0625f}, 4);
    const auto floor = raster.create_mesh(meshes::plane({4, 4})).value_or({});
    bool receiver = true;
    bool refuse_native = false;
    auto submit = [&](Vec3f at = {}) {
        stock.clear();
        need(bool(stock.draw(cube, Mat4f::translation(at), glow)), "lighting-pass test geometry");
        if (receiver)
            need(bool(stock.draw(floor, Mat4f::translation({0, -.75f, 0}), {.roughness = 1})),
                 "lighting-pass diffuse receiver");
        if (refuse_native)
            need(bool(stock.draw(cube, Mat4f::translation({100, 0, 0}) * Mat4f::scaling({0, 1, 1}), {})),
                 "off-camera singular instance for native admission failure");
    };
    submit();
    auto live = raster.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
    bool placed = false;
    auto draw = [&](View3D& view, int frames) {
#ifdef KIN_TEST_GI_MARKERS
        u32 lit_passes = 0;
#endif
        for (int i = 0; i < frames; ++i) {
#ifdef KIN_TEST_GI_MARKERS
            probe_markers = {.active = true};
#endif
            need(bool(raster.render(view, stock)), "lighting-pass stock render");
#ifdef KIN_TEST_GI_MARKERS
            probe_markers.active = false;
#endif
            const auto& stats = raster.debug_stats();
            const bool native = stock.global_illumination.probes.native_ray_query && stock.lights.points.empty() &&
                                stock.global_illumination.emitters == GiEmitters3D::Probes && !refuse_native &&
                                glow.receives_shadow;
            need(stats.gi_lit && stats.gi_resolved && stats.ray_gi_active == native, "lighting-pass backend selection");
            need(stats.ray_gi_fallback.empty() == (!stock.global_illumination.probes.native_ray_query || native),
                 "lighting-pass fallback reason");
            const bool sun_map = (!native || stock.debug.gi_view == GiView3D::Radiance) && stock.debug.gi_sun_map &&
                                 stock.lights.sun_shadow_strength > 0;
            need(stats.gi_sun_map == sun_map, "GI sun map must run only for a voxel-lighting consumer");
            need((stats.shadow_cascades > 0) == (stock.lights.sun_shadow_strength > 0),
                 "native GI must retain raster direct sun shadows and respect their strength");
#ifdef KIN_TEST_GI_MARKERS
            need(sun_map || (probe_markers.sun_allocations == 0 && probe_markers.sun_draws == 0),
                 "unused GI sun map must neither allocate nor record a depth pass");
            if (probe_markers.sun_allocations)
                need(probe_markers.sun_draws == 1, "new GI sun map must be drawn before its first consumer");
#endif
#ifdef KIN_TEST_GI_MARKERS
            const bool lighting = !native || stock.debug.gi_view == GiView3D::Radiance;
            // A small voxel volume can have empty turns at the end of its eight-render lighting cycle.
            need(probe_markers.light <= u32(lighting),
                 "voxel lighting must run only for an actual consumer: expected " + std::to_string(lighting) +
                     ", got " + std::to_string(probe_markers.light) + ", native " + std::to_string(native) +
                     ", debug " + std::to_string(int(stock.debug.gi_view)));
            lit_passes += probe_markers.light;
            need(probe_markers.trace == u32(native) && probe_markers.update == 1 && probe_markers.resolve == 1,
                 "gather/update/resolve remain recorded");
            placed = placed || probe_markers.place > 0;
#endif
            renderer.present();
        }
#ifdef KIN_TEST_GI_MARKERS
        if (!raster.debug_stats().ray_gi_active || stock.debug.gi_view == GiView3D::Radiance)
            need(lit_passes > 0, "voxel gather/debug consumer must receive current lighting");
#endif
        auto target = renderer.create_render_target({64, 64});
        std::vector<u8> pixels;
        Vec2i actual;
        {
            auto scope = renderer.scoped_render_target(target);
            renderer.clear(colors::black);
            renderer.draw_texture(view.texture(), {0, 0, 64, 64});
            need(renderer.read_rgba({0, 0, 64, 64}, pixels, actual), "lighting-pass capture");
        }
        renderer.present();
        return pixels;
    };
    auto fresh_picture = [&](int frames) {
        auto fresh = raster.create_view({64, 64}, {.samples = 1, .hdr = true}).value_or({});
        return draw(fresh, frames);
    };
    stock.global_illumination.probes.native_ray_query = true;
    const auto native_sun = draw(live, 12);
    stock.debug.gi_sun_map = false;
    need(native_sun == fresh_picture(12), "native beauty must not depend on the voxel sun map");
    stock.debug.gi_sun_map = true;
    stock.global_illumination.cell = .125f;
    stock.global_illumination.side = stock.global_illumination.height = 48;
    draw(live, 1); // GI storage recreation must preserve the backend selected before shadow planning
    stock.global_illumination.cell = .25f;
    stock.global_illumination.side = stock.global_illumination.height = 32;
    placed = false;
    submit({.5f, 0, 0});
    draw(live, 4);
#ifdef KIN_TEST_GI_MARKERS
    need(placed, "native mode must retain voxel placement after geometry changes");
#endif
    // Native -> voxel -> native and unsupported -> supported must start from the appropriate fresh history.
    stock.global_illumination.probes.native_ray_query = false;
    need(draw(live, 1) == fresh_picture(1), "native-to-voxel switch preserves first-frame voxel output");
    stock.global_illumination.probes.native_ray_query = true;
    need(draw(live, 1) == fresh_picture(1), "voxel-to-native switch preserves first-frame native output");
    stock.lights.points.push_back({.position = {0, 2, 1}, .color = {.3f, .2f, .1f}, .radius = 5});
    need(draw(live, 1) == fresh_picture(1), "unsupported scene resumes first-frame voxel lighting");
    stock.lights.points.clear();
    need(draw(live, 1) == fresh_picture(1), "supported scene resumes first-frame native gathering");
    stock.global_illumination.emitters = GiEmitters3D::Exact;
    need(draw(live, 1) == fresh_picture(1), "exact-area fallback initializes radiance and its area cache");
    stock.global_illumination.emitters = GiEmitters3D::Probes;
    need(draw(live, 1) == fresh_picture(1), "probe-only lighting resumes native gathering");
    glow.receives_shadow = false;
    submit({.5f, 0, 0});
    need(draw(live, 1) == fresh_picture(1), "a material edit on a warm native scene selects voxel lighting");
    glow.receives_shadow = true;
    submit({.5f, 0, 0});
    need(draw(live, 1) == fresh_picture(1), "restoring the material resumes native gathering");
    refuse_native = true;
    submit({.5f, 0, 0});
    std::string admission;
    need(NativeRayScene::validate_probe_scene(stock, admission), "admission-failure fixture has an eligible profile");
    need(draw(live, 1) == fresh_picture(1), "failed native preparation gets a first-frame voxel sun map");
    need(raster.debug_stats().ray_gi_fallback.find("singular") != std::string::npos,
         "native preparation failure reason is retained");
    refuse_native = false;
    submit({.5f, 0, 0});
    draw(live, 1);
    // Native renders must not refresh a retained voxel sun map; the next consumer must update it on demand.
    stock.lights.sun.direction = {-1, 2, 1};
    submit({-.5f, 0, 0});
    draw(live, 2);
    stock.global_illumination.probes.native_ray_query = false;
    const auto relit_sun = draw(live, 1);
#ifdef KIN_TEST_GI_MARKERS
    need(probe_markers.sun_draws == 1, "fallback must redraw the retained sun map after geometry/light changes");
#endif
    need(relit_sun == fresh_picture(1), "fallback refreshes the sun map after native geometry/light changes");
    stock.global_illumination.probes.native_ray_query = true;
    draw(live, 1);
    receiver = false;
    submit({.5f, 0, 0});
    draw(live, 4);
    stock.debug.gi_view = GiView3D::Irradiance;
    draw(live, 1); // this debug mode needs only probe atlases
    stock.debug.gi_view = GiView3D::Radiance;
    const auto original_radiance = draw(live, 1);
    need(original_radiance == fresh_picture(1), "first radiance debug view refreshes every skipped block");
    stock.debug.gi_view = GiView3D::Off;
    glow.emissive = 8; // strength-only edits do not rewrite voxel attributes
    submit({.5f, 0, 0});
    draw(live, 3);
    stock.debug.gi_view = GiView3D::Radiance;
    const auto changed_radiance = draw(live, 1);
    need(changed_radiance != original_radiance && changed_radiance == fresh_picture(1),
         "radiance debug sees current emission strength after skipped lighting");
    stock.debug.gi_view = GiView3D::Off;
    draw(live, 1);
    stock.debug.gi_sun_map = false;
    stock.global_illumination.probes.native_ray_query = false;
    need(draw(live, 1) == fresh_picture(1), "explicit voxel sun-march override is preserved");
    stock.debug.gi_sun_map = true;
    stock.lights.sun_shadow_strength = 0;
    draw(live, 1);
    std::cout << "PASS native GI sun-map allocation, depth-pass consumers, admission failure and raster sun shadows\n";
    std::cout << "PASS native GI lighting consumers, live backend switches, placement and debug refresh\n";
    std::cout
        << "PASS native GI asynchronous query counts, entry states, hit outcomes, cancellation and output parity\n";
    std::cout << "PASS native GI radiance/distance, closest hits, back faces, cache and bounds\n";
}
