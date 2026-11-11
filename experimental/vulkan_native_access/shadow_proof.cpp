#include "gpu_native_ray_resources.hpp"
#include "gpu_native_ray_scene.hpp"
#include "gpu_renderer2d_backend.hpp"

#include <array>
#include <cmath>
#include <iostream>
#include <kin/platform/app.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/graph_resources.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <limits>

using namespace kin;
using namespace kin::gpu;
namespace {
void check(bool value, const std::string& message) {
    if (!value)
        throw std::runtime_error(message + ": " + SDL_GetError());
}
Mesh3D quad(Renderer3D& renderer, float x, float y) {
    MeshData3D data;
    data.vertices = {
        {{-x, -y, 0}, {0, 0, 1}}, {{x, -y, 0}, {0, 0, 1}}, {{x, y, 0}, {0, 0, 1}}, {{-x, y, 0}, {0, 0, 1}}};
    data.indices = {0, 1, 2, 0, 2, 3};
    return renderer.create_mesh(data).value_or({});
}
ResourceGraphDesc graph(Vec2i size) {
    ResourceGraphDesc g;
    g.resources = {{.name = "receiver_depth",
                    .kind = GraphResourceKind::RenderAttachment,
                    .format = TextureFormat::Depth32Float,
                    .size = size},
                   {.name = "receiver_normals",
                    .kind = GraphResourceKind::RenderAttachment,
                    .format = TextureFormat::Rg16Float,
                    .size = size},
                   {.name = "sun_visibility",
                    .kind = GraphResourceKind::StorageTexture,
                    .format = TextureFormat::Rgba8,
                    .size = size,
                    .exported = true},
                   {.name = "linear_surface",
                    .kind = GraphResourceKind::RenderAttachment,
                    .format = TextureFormat::Rgba16Float,
                    .size = size},
                   {.name = "surface_depth",
                    .kind = GraphResourceKind::RenderAttachment,
                    .format = TextureFormat::Depth32Float,
                    .size = size},
                   {.name = "output", .kind = GraphResourceKind::ColorTarget, .size = size, .exported = true}};
    g.passes = {{.name = "geometry",
                 .writes = {0, 1},
                 .required_features = graph_feature::rendering3d | graph_feature::attachments},
                {.name = "ray_query_sun", .reads = {0, 1}, .writes = {2}, .required_features = graph_feature::compute},
                {.name = "surface",
                 .reads = {2},
                 .attachments = {{.resource = 3}, {.resource = 4}},
                 .required_features = graph_feature::rendering3d},
                {.name = "output", .reads = {3}, .writes = {5}, .required_features = graph_feature::rendering3d}};
    return g;
}
struct Picture {
    std::vector<u8> visibility, shaded;
};
} // namespace
void check_native_shadow(App& app) {
    auto& window =
        app.create_window({.title = "native directional shadows", .width = 192, .height = 128, .hidden = true});
    auto backend = std::make_unique<GpuRenderer2DBackend>(window, false, true);
    auto* gpu = backend.get();
    Renderer2D renderer(std::move(backend));
    Renderer3D raster(renderer);
    auto receiver = quad(raster, 3, 1.5f), blocker = quad(raster, .6f, .4f);
    check(receiver && blocker, "shadow raster meshes");
    NativeRayScene cache(gpu->native_device(), KIN_VK_SHADOW_SHADER);
    std::ifstream shader_file(KIN_VK_SHADOW_MATERIAL, std::ios::binary);
    std::vector<u8> bytes((std::istreambuf_iterator<char>(shader_file)), {});
    auto shader = raster.create_material_shader(bytes).value_or({});
    check(bool(shader), "shadow material shader");
    ResourceGraphCompiler compiler;
    GraphResources resources;
    std::string error;
    Material3D material;
    material.double_sided = true;
    material.roughness = 1;
    material.set_emission({0, 0, .12f});
    Camera3D camera = Camera3D::look_at({0, 0, 6}, {}, 40);
    camera.z_far = 30;
    Vec2i size{160, 96};
    Mat4f world;
    Vec3f light{2, 0, 1};
    float distance = 10;
    bool blocked = true;
    const auto read = [&](const Texture& image) {
        auto target = renderer.create_render_target(size);
        auto scope = renderer.scoped_render_target(target);
        renderer.clear(colors::transparent);
        renderer.draw_texture(image, {0, 0, float(size.x), float(size.y)});
        std::vector<u8> pixels;
        Vec2i actual;
        check(renderer.read_rgba({0, 0, float(size.x), float(size.y)}, pixels, actual) && actual == size,
              "shadow proof readback");
        return pixels;
    };
    const auto picture = [&](bool apply = true, bool receives = true) {
        Scene3D source;
        source.camera = camera;
        source.lights.sun = {.direction = world.apply_vector(light), .color = {.7f, 0, 0}};
        source.lights.fill = {.direction = world.apply_vector({0, 0, 1}), .color = {0, .2f, 0}};
        source.lights.ambient = {.05f, .05f, .05f};
        check(bool(source.draw(receiver, world, material)), "receiver source");
        if (blocked)
            check(bool(source.draw(blocker, world * Mat4f::translation({4, .6f, 2}), material)), "blocker source");
        check(cache.prepare(source, error), error);
        const auto g = graph(size);
        const auto& plan = compiler.compile(g, available_graph_features(renderer));
        check(bool(plan) && resources.prepare(renderer, g, plan), "shadow graph preparation");
        Scene3D shading;
        shading.camera = source.camera;
        shading.lights = source.lights;
        // The source keeps stock opaque materials for geometry/RT admission. Only the surface consumer
        // substitutes the existing direct-light callback; mesh transforms and the camera stay identical.
        auto shaded_material = material;
        shaded_material.shader = shader;
        shaded_material.receives_shadow = receives;
        shaded_material.shader_params[0] = apply ? 1 : 0;
        const std::array images{resources.texture(2)};
        shaded_material.inputs = raster.create_material_inputs(shader, images, {}).value_or({});
        check(bool(shaded_material.inputs), "visibility material binding");
        check(bool(shading.draw(receiver, world, shaded_material)), "shaded receiver");
        if (blocked)
            check(bool(shading.draw(blocker, world * Mat4f::translation({4, .6f, 2}), shaded_material)),
                  "shaded blocker");
        auto prepared = raster.prepare(shading).value_or({});
        check(bool(prepared), "shadow surface preparation");
        const std::array<std::function<bool()>, 4> operations{
            [&] {
                auto status = raster.render_geometry({resources.texture(0), resources.texture(1)}, source);
                check(bool(status) && raster.debug_stats().geometry_instances == 1,
                      "raster culls off-camera blocker while retaining receiver");
                return true;
            },
            [&] {
                return gpu->record_native_shadow(
                    cache, resources.texture(2), {resources.texture(0), resources.texture(1)},
                    {.camera = camera, .toward_light = source.lights.sun.direction, .max_distance = distance}, error);
            },
            [&] {
                return bool(raster.render_surface(
                    {.depth = resources.texture(4), .linear_colour = resources.texture(3)}, prepared));
            },
            [&] { return bool(raster.render_output(resources.target(5), resources.texture(3))); }};
        check(resources.execute(plan, operations), "shadow graph execution: " + error);
        Picture result;
        // The whole geometry -> query -> selected-light shading sequence records before any readback.
        result.shaded = read(resources.texture(5));
        result.visibility = read(resources.texture(2));
        renderer.present();
        return result;
    };
    // Analytic ray/plane oracle, independent of the GPU depth or reconstructed receiver positions.
    const auto verify = [&](const Picture& image, bool expect_blocker) {
        unsigned shadowed = 0, lit = 0, background = 0;
        auto inverse = world.inverse();
        for (int y = 2; y < size.y - 2; y += 3)
            for (int x = 2; x < size.x - 2; x += 3) {
                auto ray = camera.ray({float(x) + .5f, float(y) + .5f}, {0, 0, float(size.x), float(size.y)});
                auto origin = inverse.apply(ray.origin), direction = inverse.apply_vector(ray.direction);
                auto p = origin + direction * (-origin.z / direction.z);
                const bool inside = std::abs(p.x) < 3 && std::abs(p.y) < 1.5f;
                if (std::abs(std::abs(p.x) - 3) < .06f || std::abs(std::abs(p.y) - 1.5f) < .06f)
                    continue;
                const float hit_x = p.x + 2 * light.x / light.z - 4;
                const float hit_y = p.y + 2 * light.y / light.z - .6f;
                if (std::abs(std::abs(hit_x) - .6f) < .06f || std::abs(std::abs(hit_y) - .4f) < .06f)
                    continue;
                const bool hit = inside && expect_blocker && std::abs(hit_x) < .6f && std::abs(hit_y) < .4f;
                const auto value = image.visibility[(y * size.x + x) * 4];
                check(hit ? value < 5 : value > 250,
                      "analytic world-space directional visibility at " + std::to_string(x) + "," + std::to_string(y));
                if (hit)
                    ++shadowed;
                else if (inside)
                    ++lit;
                else
                    ++background;
            }
        check(lit > 100 && background > 10 && (!expect_blocker || shadowed > 5), "shadow oracle coverage");
    };
    auto first = picture();
    verify(first, true);
    auto builds = cache.stats();
    auto unshadowed = picture(false);
    check(cache.stats().blas_builds == builds.blas_builds && cache.stats().tlas_builds == builds.tlas_builds,
          "stable shadows reuse AS");
    unsigned replaced_sun = 0, unchanged_lit = 0;
    for (std::size_t i = 0; i < first.visibility.size(); i += 4) {
        if (first.visibility[i] < 5) {
            check(first.shaded[i] + 20 < unshadowed.shaded[i], "shadow removes sun illumination");
            check(std::abs(int(first.shaded[i + 1]) - unshadowed.shaded[i + 1]) <= 2 &&
                      std::abs(int(first.shaded[i + 2]) - unshadowed.shaded[i + 2]) <= 2,
                  "fill, ambient and emission survive sun shadow");
            ++replaced_sun;
        } else {
            for (int c = 0; c < 3; ++c)
                check(std::abs(int(first.shaded[i + c]) - unshadowed.shaded[i + c]) <= 2, "lit surface unchanged");
            ++unchanged_lit;
        }
    }
    check(replaced_sun > 20 && unchanged_lit > 100, "selected sun composition coverage");
    auto no_receive = picture(true, false);
    check(no_receive.shaded == unshadowed.shaded, "receives_shadow=false preserves unshadowed surface");
    // Camera motion and a cropped projection affect receiver reconstruction, never AS content.
    camera = Camera3D::look_at({.4f, -.2f, 6}, {0, 0, 0}, 43);
    camera.window = {.08f, .04f, .85f, .88f};
    verify(picture(), true);
    check(cache.stats().blas_builds == builds.blas_builds && cache.stats().tlas_builds == builds.tlas_builds,
          "camera/crop changes reuse BLAS and TLAS");
    camera.projection = Projection3D::Orthographic;
    camera.height = 4;
    camera.z_far = 30;
    verify(picture(), true);
    size = {137, 91}; // non-workgroup-multiple resize
    verify(picture(), true);
    world = Mat4f::translation({7, -3, 5}) * Mat4f::rotation_y(27);
    camera = Camera3D::look_at(world.apply({0, 0, 6}), world.apply({0, 0, 0}), 40, world.apply_vector({0, 1, 0}));
    verify(picture(), true);
    check(cache.stats().blas_builds == builds.blas_builds, "world transform edits retain BLAS");
    distance = 2;
    verify(picture(), false);
    distance = 10;
    light = {0, 0, 1};
    verify(picture(), false); // changed light no longer reaches offscreen blocker
    light = {2, 0, 1};
    blocked = false;
    verify(picture(), false); // receiver remains a caster: no self-shadow acne
    // Parameter admission fails before native recording; the same frame remains usable.
    NativeRayShadow invalid{.camera = camera};
    const GeometryTargets3D geometry{resources.texture(0), resources.texture(1)};
    invalid.toward_light = {};
    check(!gpu->record_native_shadow(cache, resources.texture(2), geometry, invalid, error), "zero light refusal");
    invalid.toward_light = {0, 0, std::numeric_limits<float>::quiet_NaN()};
    check(!gpu->record_native_shadow(cache, resources.texture(2), geometry, invalid, error),
          "non-finite light refusal");
    invalid.toward_light = {0, 0, 1};
    invalid.max_distance = invalid.min_distance;
    check(!gpu->record_native_shadow(cache, resources.texture(2), geometry, invalid, error),
          "invalid ray interval refusal");
    invalid.max_distance = 10;
    invalid.normal_offset = -1;
    check(!gpu->record_native_shadow(cache, resources.texture(2), geometry, invalid, error), "negative offset refusal");
    invalid.normal_offset = .002f;
    invalid.camera.z_near = 0;
    check(!gpu->record_native_shadow(cache, resources.texture(2), geometry, invalid, error), "singular camera refusal");
    invalid.camera = camera;
    check(gpu->record_native_shadow(cache, resources.texture(2), geometry, invalid, error),
          "valid record after refused parameters: " + error);
    renderer.present();
    cache.clear();
    gpu->native_device().wait_idle();
    check(cache.stats().native_bytes == 0, "shadow native cache retired");
    std::cout << "PASS directional shadows: raster receivers, perspective/ortho/crop, off-camera caster, resize and "
                 "sun-only composition\n";
}
