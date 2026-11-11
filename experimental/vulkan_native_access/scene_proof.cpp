#include "gpu_native_ray_resources.hpp"
#include "gpu_native_ray_scene.hpp"
#include "gpu_renderer2d_backend.hpp"

#include <iostream>
#include <kin/platform/app.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <limits>

using namespace kin;
using namespace kin::gpu;
namespace {
void check(bool value, const std::string& why) {
    if (!value)
        throw std::runtime_error(why + ": " + SDL_GetError());
}
Mesh3D triangle(Renderer3D& renderer, float width = .75f, bool indexed = false) {
    MeshData3D data;
    data.vertices = {{{-width, -.75f, 0}}, {{width, -.75f, 0}}, {{0, .75f, 0}}};
    if (indexed) {
        auto first = data.vertices;
        for (auto& v : first)
            v.position.x += 10;
        first.insert(first.end(), data.vertices.begin(), data.vertices.end());
        data.vertices = std::move(first);
        data.indices = {0, 1, 2, 3, 4, 5};
    }
    auto mesh = renderer.create_mesh(data);
    check(bool(mesh), "create raster mesh");
    return *mesh;
}
void inputs(GpuFrame& frame, const GpuTexture& depth, const GpuTexture& normals) {
    SDL_GPUColorTargetInfo c{};
    c.texture = normals.handle();
    c.load_op = SDL_GPU_LOADOP_CLEAR;
    c.store_op = SDL_GPU_STOREOP_STORE;
    c.clear_color = {0, 0, 0, 0};
    c.cycle = true;
    SDL_GPUDepthStencilTargetInfo z{};
    z.texture = depth.handle();
    z.load_op = SDL_GPU_LOADOP_CLEAR;
    z.store_op = SDL_GPU_STOREOP_STORE;
    z.clear_depth = .5f;
    z.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
    z.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
    z.cycle = true;
    auto* pass = SDL_BeginGPURenderPass(frame.command_buffer(), &c, 1, &z);
    check(pass, "scene input clear");
    SDL_EndGPURenderPass(pass);
}
} // namespace
void check_native_scene(App& app) {
    auto& window = app.create_window({.title = "native scene cache", .width = 64, .height = 64, .hidden = true});
    auto backend = std::make_unique<GpuRenderer2DBackend>(window, false, true);
    auto* gpu = backend.get();
    Renderer2D renderer(std::move(backend));
    Renderer3D raster(renderer);
    auto& device = gpu->native_device();
    auto mesh = triangle(raster);
    Material3D opaque;
    opaque.double_sided = true;
    Scene3D scene;
    check(bool(scene.draw(mesh, Mat4f::identity(), opaque)), "submit scene caster");
    NativeRayScene cache(device, KIN_VK_SHADER);
    std::string error;
    auto output = device.create_target(64, 64, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                       SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
    auto depth = device.create_target(64, 64, SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
                                      SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET);
    auto normals = device.create_target(64, 64, SDL_GPU_TEXTUREFORMAT_R16G16_FLOAT,
                                        SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
    auto submit = [&](Scene3D& source, bool center_hit) {
        check(cache.prepare(source, error), error);
        auto frame = device.begin_frame();
        inputs(frame, depth, normals);
        check(cache.record(frame, output, depth, normals, error), error);
        frame.submit();
        std::vector<u8> pixels;
        check(device.read_texture_rgba(output, pixels), "scene visibility readback");
        const auto i = (32 * 64 + 32) * 4;
        check(pixels[i + (center_hit ? 0 : 2)] > 250 && pixels[i + (center_hit ? 2 : 0)] < 5, "scene center hit/miss");
    };
    check(cache.prepare(scene, error), error);
    {
        auto pinned = device.begin_frame();
        inputs(pinned, depth, normals);
        SDL_GPUStorageTextureReadWriteBinding binding{};
        binding.texture = output.handle();
        auto* hold = SDL_BeginGPUComputePass(pinned.command_buffer(), &binding, 1, nullptr, 0);
        check(hold, "pin output backing before cancellation");
        SDL_EndGPUComputePass(hold);
        auto canceled = device.begin_frame();
        inputs(canceled, depth, normals);
        check(cache.record(canceled, output, depth, normals, error), error);
        auto other = device.begin_frame();
        check(!cache.record(other, output, depth, normals, error), "unsubmitted AS recording rejection");
    }
    check(cache.stats().blas_builds == 0 && cache.stats().tlas_builds == 0, "canceled builds were not published");
    submit(scene, true);
    check(cache.stats().blas_builds == 1 && cache.stats().tlas_builds == 1, "initial BLAS/TLAS builds");
    for (unsigned i = 0; i < 36; ++i) {
        scene.camera.position = {1000.f + float(i), 0, 100};
        submit(scene, true);
    }
    check(cache.stats().blas_builds == 1 && cache.stats().tlas_builds == 1, "camera motion and stable frames reuse AS");
    // Raw exposed instance edits must be seen even without a revision notification.
    Scene3D exposed;
    auto span = exposed.add_instances(mesh, 1, opaque);
    check(bool(span), "exposed scene instances");
    (*span)[0].transform = Mat4f::translation({4, 0, 0});
    submit(exposed, false);
    check(cache.stats().blas_builds == 1, "transform edits reuse BLAS");
    (*span)[0].transform = Mat4f::scaling({-1, 2, .5f});
    submit(exposed, true);
    // Submit two scene versions before reading either result. Each keeps its own TLAS/input storage.
    {
        auto old_output =
            device.create_target(64, 64, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                                 SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        check(cache.prepare(scene, error), error);
        auto first = device.begin_frame();
        inputs(first, depth, normals);
        check(cache.record(first, old_output, depth, normals, error), error);
        first.submit();
        (*span)[0].transform = Mat4f::translation({4, 0, 0});
        check(cache.prepare(exposed, error), error);
        auto second = device.begin_frame();
        inputs(second, depth, normals);
        check(cache.record(second, output, depth, normals, error), error);
        second.submit();
        std::vector<u8> before, after;
        check(device.read_texture_rgba(old_output, before) && device.read_texture_rgba(output, after),
              "queued scene versions");
        const auto pixel = (32 * 64 + 32) * 4;
        check(before[pixel] > 250 && after[pixel + 2] > 250, "queued transforms preserve earlier visibility");
    }
    auto tlas = cache.stats().tlas_builds;
    // Retained batches use their complete current rows, without camera/group culling.
    std::vector<MeshInstance3D> rows(2);
    rows[0].transform = Mat4f::translation({5, 0, 0});
    auto batch = InstanceBatch3D::create(mesh, rows);
    check(bool(batch), "retained batch");
    Scene3D retained;
    check(bool(retained.draw_instanced(*batch, opaque)), "retained batch scene");
    submit(retained, true);
    rows[1].transform = Mat4f::translation({5, 0, 0});
    check(bool(batch->update(1, std::span<const MeshInstance3D>{rows}.subspan(1))), "batch transform update");
    submit(retained, false);
    check(cache.stats().blas_builds == 1 && cache.stats().tlas_builds > tlas, "batch edits rebuild TLAS only");
    // One mesh serves multiple instances, and a second mesh gets exactly one new BLAS.
    auto replacement = triangle(raster, .25f, true);
    Scene3D replaced;
    check(bool(replaced.draw(replacement, Mat4f::identity(), opaque)), "replacement mesh");
    submit(replaced, true);
    check(cache.stats().blas_builds == 2 && cache.stats().cached_meshes == 1,
          "mesh replacement invalidates BLAS and evicts removed mesh");
    Scene3D empty;
    submit(empty, false);
    check(cache.stats().instances == 0 && cache.stats().cached_meshes == 0, "removal produces empty TLAS");
    Scene3D invalid;
    auto mask = opaque;
    mask.blend = Blend3D::Mask;
    check(bool(invalid.draw(mesh, Mat4f::identity(), mask)), "masked scene");
    check(!cache.prepare(invalid, error) && error.find("opaque") != std::string::npos, "unsupported caster refusal");
    {
        auto frame = device.begin_frame();
        check(!cache.record(frame, output, depth, normals, error), "failed preparation cannot trace stale TLAS");
    }
    mask.casts_shadow = false;
    Scene3D excluded;
    check(bool(excluded.draw(mesh, Mat4f::identity(), mask)), "excluded caster");
    submit(excluded, false);
    Scene3D singular;
    check(bool(singular.draw(mesh, Mat4f::scaling({0, 1, 1}), opaque)), "singular source");
    check(!cache.prepare(singular, error), "singular RT instance rejection");
    NativeRayScene limited(device, KIN_VK_SHADER, {.meshes = 1, .instances = 1, .bytes = 1});
    check(!limited.prepare(scene, error), "native memory budget refusal");
    Scene3D crowded;
    check(bool(crowded.draw(mesh, Mat4f::identity(), opaque)), "first crowded instance");
    check(bool(crowded.draw(mesh, Mat4f::translation({2, 0, 0}), opaque)), "second crowded instance");
    check(!limited.prepare(crowded, error), "instance budget refusal");
    // One-sided normals follow world winding, including mirror parity.
    auto single = opaque;
    single.double_sided = false;
    Scene3D back;
    check(bool(back.draw(mesh, Mat4f::identity(), single)), "one-sided backface");
    submit(back, false);
    Scene3D mirrored;
    check(bool(mirrored.draw(mesh, Mat4f::scaling({-1, 1, 1}), single)), "mirrored one-sided face");
    submit(mirrored, true);
    cache.clear();
    device.wait_idle();
    check(cache.stats().native_bytes == 0, "scene native buffers retire after clear");
    std::cout << "PASS scene BLAS/TLAS cache, mutations, cancellation, budgets and sidedness\n";
}
