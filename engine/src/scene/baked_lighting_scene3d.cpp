#include <algorithm>
#include <atomic>
#include <cmath>
#include <kin/core/jobs.hpp>
#include <kin/ecs/scene3d.hpp>
#include <kin/platform/log.hpp>
#include <kin/render3d/material_asset3d.hpp>
#include <kin/render3d/terrain3d.hpp>
#include <kin/scene/baked_lighting_scene3d.hpp>
#include <limits>
#include <memory>
#include <unordered_map>

namespace kin {

namespace {

// Bakes made by this process: a running scene loads its bake again after one (into its folder or another).
std::atomic<u64> bakes_made{0};

// The active SceneEnvironment3D, as apply_scene3d_settings chooses it: the enabled one of the highest priority, ties
// to the lowest id.
flecs::entity active_environment(EcsWorld& world) {
    flecs::entity selected;
    i32 priority = std::numeric_limits<i32>::min();
    world.each([&](flecs::entity entity, const SceneEnvironment3D& settings) {
        if (settings.enabled && (!selected || settings.priority > priority ||
                                 (settings.priority == priority && entity.id() < selected.id()))) {
            selected = entity;
            priority = settings.priority;
        }
    });
    return selected;
}

// Materials' pictures read back once each (their colours as stored), for the bake to read.
struct Pictures {
    Renderer3D& renderer;
    std::vector<std::pair<Texture, std::unique_ptr<Renderer3D::TextureColors3D>>> read;

    BakeTexture3D of(const Texture& texture, const Material3D& m, MaterialMap3D map) {
        if (!texture)
            return {};
        auto found = std::find_if(read.begin(), read.end(), [&](const auto& entry) { return entry.first == texture; });
        if (found == read.end()) {
            auto colors = renderer.read_texture_colors(texture, 256);
            read.emplace_back(texture, std::make_unique<Renderer3D::TextureColors3D>(
                                           colors ? std::move(*colors) : Renderer3D::TextureColors3D{}));
            found = read.end() - 1;
        }
        const auto& slot = found->second;
        if (slot->rgba.empty())
            return {};
        // (A map's own sampler where it has one, else the material's wrap.)
        const auto& sampler = m.texture_samplers[u32(map)];
        const Wrap3D wrap = sampler ? sampler->wrap_u : m.wrap_u;
        return {slot->rgba, slot->size, true, wrap != Wrap3D::Clamp, m.uv_scale, m.uv_offset};
    }
};

// A material's diffuse colour and its light, with their pictures (Material3D: the base colour without what a metal
// reflects; the emission as the stock shaders give it).
void material_light(const Material3D& m, Color tint, Pictures& pictures, BakeSurface3D& surface) {
    const LinearRgb base = linear_rgb(m.base_color_linear());
    const LinearRgb t = to_linear_rgb(tint);
    const f32 diffuse = 1.0f - std::clamp(m.metallic, 0.0f, 1.0f);
    surface.albedo = {base.r * t.r * diffuse, base.g * t.g * diffuse, base.b * t.b * diffuse};
    surface.albedo_texture = pictures.of(m.texture, m, MaterialMap3D::BaseColor);
    if (m.unlit) {
        // An unlit surface shows its colour as it is: light as much as it shows.
        surface.emission = {base.r * t.r, base.g * t.g, base.b * t.b};
        surface.emission_texture = surface.albedo_texture;
        surface.emission_uses_base_uv = true;
        surface.albedo = {};
        return;
    }
    // Independent: the emission colour times the map (white without); else a share of the emissive map, or of the base
    // colour (and its map) without one.
    if (m.emission_mode == EmissionMode3D::Independent) {
        surface.emission = m.emission_color * m.emissive;
        surface.emission_texture = pictures.of(m.emissive_texture, m, MaterialMap3D::Emissive);
    } else if (m.emissive_texture) {
        surface.emission = LinearRgb{1, 1, 1} * m.emissive;
        surface.emission_texture = pictures.of(m.emissive_texture, m, MaterialMap3D::Emissive);
    } else {
        surface.emission = base * m.emissive;
        surface.emission_texture = surface.albedo_texture;
        surface.emission_uses_base_uv = true;
    }
}

u32 mix(u32 hash, const void* bytes, std::size_t size) { // FNV-1a
    const auto* p = static_cast<const unsigned char*>(bytes);
    for (std::size_t i = 0; i < size; ++i)
        hash = (hash ^ p[i]) * 16777619u;
    return hash;
}

// What a bake of `world` is made from, as a number (never 0): the lights it takes in, and what stands still and where.
// A sum over them, whatever their order.
u32 bake_inputs(EcsWorld& world, const SceneEnvironment3D& settings) {
    constexpr u32 seed = 2166136261u;
    u32 sum = 0;
    const auto add_light = [&](LightBake3D bake, LinearRgb color, Vec3f at, f32 radius, u32 kind) {
        if (bake == LightBake3D::Realtime)
            return;
        u32 h = mix(seed, &kind, sizeof(kind));
        h = mix(h, &bake, sizeof(bake));
        h = mix(h, &color, sizeof(color));
        h = mix(h, &radius, sizeof(radius));
        const i32 place[3] = {static_cast<i32>(std::lround(at.x * 100.0f)),
                              static_cast<i32>(std::lround(at.y * 100.0f)),
                              static_cast<i32>(std::lround(at.z * 100.0f))};
        sum += mix(h, place, sizeof(place));
    };
    add_light(settings.lights.sun.bake, settings.lights.sun.color, settings.lights.sun.direction, 0.0f, 1);
    add_light(settings.lights.fill.bake, settings.lights.fill.color, settings.lights.fill.direction, 0.0f, 2);
    world.each([&](flecs::entity, const WorldTransform3D& placed, const PointLight3D& light) {
        if (light.enabled)
            add_light(light.bake, light.color, placed.position(), light.radius, 3);
    });
    world.each([&](flecs::entity, const WorldTransform3D& placed, const SpotLight3D& light) {
        if (light.enabled)
            add_light(light.bake, light.color, placed.position(), light.radius, 4);
    });
    world.each([&](flecs::entity entity, const WorldTransform3D& placed, const StaticLighting3D& baked) {
        const auto* mesh = entity.get<MeshRenderer3D>();
        const auto* model = entity.get<ModelRenderer3D>();
        if (!(baked.texel_scale > 0.0f) || !((mesh && mesh->visible && mesh->mesh) || (model && model->visible)))
            return;
        i32 place[16];
        for (u32 k = 0; k < 16; ++k)
            place[k] = static_cast<i32>(std::lround(placed.matrix.m[k] * 100.0f));
        u32 h = mix(seed, place, sizeof(place));
        const u32 parts = model && model->model ? static_cast<u32>(model->model->parts.size()) : 0u;
        sum += mix(h, &parts, sizeof(parts));
    });
    return sum != 0 ? sum : 1u;
}

} // namespace

SceneBakedLighting3D::SceneBakedLighting3D(Renderer3D& renderer, std::filesystem::path content)
    : _renderer(renderer), _content(std::move(content)) {}

void SceneBakedLighting3D::reload() {
    _tried = false;
    _baked = {};
}

Status3D SceneBakedLighting3D::update(EcsWorld& world, Scene3D& scene) {
    const flecs::entity environment = active_environment(world);
    const SceneEnvironment3D* settings = environment ? environment.get<SceneEnvironment3D>() : nullptr;
    const std::string name = settings ? settings->baked_lighting : std::string{};
    const u64 made = bakes_made.load(std::memory_order_acquire);
    if (name != _name || made != _made) {
        _name = name;
        _made = made;
        _tried = false;
        _baked = {};
    }
    if (!name.empty() && !_tried) {
        _tried = true;
        const std::filesystem::path folder = _content.empty() ? std::filesystem::path(name) : _content / name;
        auto data = load_baked_lighting(folder);
        if (!data) {
            scene.baked_lighting = {};
            return status3d(false, data.diagnostics);
        }
        // A bake this device cannot draw (a back end without baked lighting, the browser's): drawn without it, said
        // once (a bake that cannot be read, above, fails the update that tries it).
        auto uploaded = _renderer.create_baked_lighting(*data);
        if (!uploaded) {
            scene.baked_lighting = {};
            KIN_LOG_WARN_F("render", "3D: the scene's baked lighting is not drawn: it cannot be made here",
                           (LogFields{{.name = "bake", .value = name},
                                      {.name = "error", .value = diagnostics3d_text(uploaded.diagnostics)}}));
            return status3d(true);
        }
        _baked = *uploaded;
        if (data->made_from != 0 && data->made_from != bake_inputs(world, *settings))
            KIN_LOG_WARN_F("render",
                           "3D: the scene has changed since its lighting was baked (its baked lights, or what "
                           "stands still): bake it again",
                           (LogFields{{.name = "bake", .value = name}}));
    }
    scene.baked_lighting = _baked;
    return status3d(true);
}

Result3D<LightBakeStats3D> bake_scene_lighting(EcsWorld& world, Renderer3D& renderer,
                                               const std::filesystem::path& content,
                                               const std::filesystem::path& folder, const LightBakeControl3D& control,
                                               const Scene3D* scene) {
    const auto fail = [](std::string why) {
        return Result3D<LightBakeStats3D>{std::nullopt, {"bake_scene_lighting: " + std::move(why)}};
    };
    if (folder.empty() || folder.is_absolute()) {
        return fail("the folder must be a relative path in the content");
    }
    const flecs::entity environment = active_environment(world);
    const SceneEnvironment3D defaults{};
    const SceneEnvironment3D& settings = environment ? *environment.get<SceneEnvironment3D>() : defaults;

    // The lights: the environment's sun, fill and ambient light, and every enabled light entity.
    Lights3D lights = settings.lights;
    lights.points.clear();
    lights.spots.clear();
    world.each([&](flecs::entity, const WorldTransform3D& placed, const PointLight3D& light) {
        if (light.enabled)
            lights.points.push_back({.position = placed.position(),
                                     .color = light.color,
                                     .radius = light.radius,
                                     .size = light.size,
                                     .bake = light.bake});
    });
    world.each([&](flecs::entity, const WorldTransform3D& placed, const SpotLight3D& light) {
        if (!light.enabled)
            return;
        const Vec3f axis = placed.matrix.apply_vector({0.0f, 0.0f, -1.0f});
        lights.spots.push_back({.position = placed.position(),
                                .direction = length_squared(axis) > 0.0f ? normalize(axis) : Vec3f{0.0f, -1.0f, 0.0f},
                                .color = light.color,
                                .radius = light.radius,
                                .size = light.size,
                                .inner_angle = light.inner_angle,
                                .outer_angle = light.outer_angle,
                                .bake = light.bake});
    });

    // What stands still: each entity's parts in order, read back as drawn.
    struct Entity {
        flecs::entity entity;
        u32 first_surface = 0; // its parts' surfaces, in part order (those not baked: none)
        std::vector<i32> part_surface;
    };
    std::vector<Entity> entities;
    std::vector<std::unique_ptr<MeshData3D>> meshes;
    // Read back once a mesh, however many copies of it stand about.
    std::unordered_map<const IMeshBackend3D*, const MeshData3D*> read_meshes;
    std::vector<BakeSurface3D> surfaces;
    LightmapLayouts3D layouts; // of the meshes that had no lightmap UVs of their own
    Pictures pictures{renderer, {}};
    const auto add = [&](Entity& owner, const Mesh3D& mesh, const Mat4f& transform, const Material3D& material,
                         Color tint, bool lightmapped, f32 texel_scale) -> bool {
        // (A light's glow or a ghost drawn additively stops none of it, and gives none back.)
        const auto known = read_meshes.find(mesh.backend().get());
        Result3D<MeshData3D> data;
        if (known == read_meshes.end())
            data = renderer.read_mesh(mesh);
        if (known == read_meshes.end() && !data) {
            KIN_LOG_WARN_F(
                "render", "3D bake: a mesh could not be read back: left out",
                (LogFields{{.name = "reason", .value = data.diagnostics.empty() ? "" : data.diagnostics[0]}}));
            owner.part_surface.push_back(-1);
            return false;
        }
        if (known == read_meshes.end()) {
            meshes.push_back(std::make_unique<MeshData3D>(std::move(*data)));
            read_meshes.emplace(mesh.backend().get(), meshes.back().get());
        }
        BakeSurface3D surface;
        surface.mesh = known == read_meshes.end() ? meshes.back().get() : known->second;
        surface.transform = transform;
        material_light(material, tint, pictures, surface);
        surface.lightmapped = lightmapped && surface.mesh->lightmapped();
        if (const auto& layout = mesh.backend()->lightmap_layout;
            surface.lightmapped && layout && std::ranges::find(layouts, layout) == layouts.end())
            layouts.push_back(layout);
        surface.texel_scale = texel_scale;
        surface.double_sided = material.double_sided;
        surface.blend = material.blend;
        surface.alpha = material.base_color_linear().a * static_cast<f32>(tint.a) / 255.0f;
        surface.alpha_cutoff = material.alpha_cutoff;
        owner.part_surface.push_back(static_cast<i32>(surfaces.size()));
        surfaces.push_back(surface);
        return true;
    };
    world.each([&](flecs::entity entity, const WorldTransform3D& placed, const StaticLighting3D& baked) {
        if (!(baked.texel_scale > 0.0f))
            return;
        Entity owner{entity, static_cast<u32>(surfaces.size()), {}};
        if (const auto* r = entity.get<MeshRenderer3D>(); r && r->visible && r->mesh && !r->mesh.skinned()) {
            add(owner, r->mesh, placed.matrix, r->material, r->tint, baked.lightmapped, baked.texel_scale);
        } else if (const auto* m = entity.get<ModelRenderer3D>(); m && m->visible && m->model) {
            const MaterialBinding3D* bound = bound_materials3d(entity, *m); // (the materials it is drawn with)
            for (std::size_t p = 0; p < m->model->parts.size(); ++p) {
                const ModelPart3D& part = m->model->parts[p];
                if (!part.mesh || part.mesh.skinned() || part.skin >= 0) {
                    owner.part_surface.push_back(-1);
                    continue;
                }
                add(owner, part.mesh, placed.matrix * part.transform, bound ? bound->materials[p] : part.material,
                    m->tint, baked.lightmapped, baked.texel_scale);
            }
        } else {
            return;
        }
        entities.push_back(std::move(owner));
    });
    if (surfaces.empty()) {
        return fail("no StaticLighting3D entity with a mesh or model to bake");
    }

    // The terrains: no lightmap of their own (they read the probes), but they hide and bounce light.
    world.each([&](flecs::entity entity, const TerrainRenderer3D& terrain) {
        if (!terrain.enabled || terrain.terrain.id.empty())
            return;
        auto read = read_terrain_mesh3d(content / terrain.terrain.id);
        if (!read) {
            KIN_LOG_WARN_F("render", "3D bake: a terrain could not be read: left out",
                           (LogFields{{.name = "reason", .value = read.diagnostics.front()}}));
            return;
        }
        meshes.push_back(std::make_unique<MeshData3D>(std::move(read->mesh)));
        const auto* placed = entity.get<WorldTransform3D>();
        BakeSurface3D surface;
        surface.mesh = meshes.back().get();
        surface.transform = Mat4f::translation(placed ? placed->position() : Vec3f{});
        surface.albedo = read->color;
        surface.lightmapped = false;
        surfaces.push_back(surface);
    });

    LightBakeControl3D run = control;
    if (!run.jobs)
        run.jobs = &default_job_system();
    // The sky as drawn: the procedural sky's panorama, else the environment's picture, else the hemisphere.
    const Lights3D& drawn = scene ? scene->lights : settings.lights;
    const bool sky_lights = (scene ? scene->sky.enabled : settings.sky.enabled) && drawn.sky_lights_scene;
    BakeSky3D sky = bake_sky(drawn);
    Renderer3D::EnvironmentPicture3D picture;
    if (sky_lights || drawn.environment) {
        auto read = sky_lights ? renderer.read_sky_environment() : renderer.read_environment(drawn.environment);
        if (read) {
            picture = std::move(*read);
            sky.panorama = picture.rgb;
            sky.panorama_size = picture.size;
            sky.intensity = drawn.environment_intensity;
            sky.rotation = sky_lights ? 0.0f : drawn.environment_rotation;
        } else {
            KIN_LOG_WARN("render", "3D bake: the sky's picture could not be read: baked with the ambient light "
                                   "(render the scene once before baking)");
        }
    }
    auto baked = bake_lighting(surfaces, lights, sky, settings.bake, run);
    if (!baked) {
        return Result3D<LightBakeStats3D>{std::nullopt, baked.diagnostics};
    }
    // The placements laid out again by entity: each entity's parts one after another (a part not baked: none), so
    // that StaticLighting3D::lightmap plus the part's index finds its own.
    BakedLightingData3D out;
    out.pages = std::move(baked->pages);
    out.probes = std::move(baked->probes);
    out.stats = baked->stats;
    out.made_from = bake_inputs(world, settings);
    out.layouts = std::move(layouts);
    std::vector<u32> first(entities.size(), 0);
    for (std::size_t e = 0; e < entities.size(); ++e) {
        first[e] = static_cast<u32>(out.placements.size());
        for (const i32 s : entities[e].part_surface)
            out.placements.push_back(s >= 0 ? baked->placements[static_cast<std::size_t>(s)] : LightmapPlacement3D{});
    }
    if (Status3D saved = save_baked_lighting(out, content / folder); !saved) {
        return Result3D<LightBakeStats3D>{std::nullopt, saved.diagnostics};
    }
    // What was not baked this time (hidden, left out) keeps no place from a bake before: it would read another copy's.
    std::vector<flecs::entity> stale;
    world.each([&](flecs::entity entity, const StaticLighting3D& component) {
        if (component.lightmap != 0 &&
            std::ranges::none_of(entities, [&](const Entity& e) { return e.entity.id() == entity.id(); }))
            stale.push_back(entity);
    });
    for (flecs::entity entity : stale) {
        entity.ensure<StaticLighting3D>().lightmap = 0;
        entity.modified<StaticLighting3D>();
    }
    for (std::size_t e = 0; e < entities.size(); ++e) {
        bool any = false;
        for (const i32 s : entities[e].part_surface)
            any = any || (s >= 0 && surfaces[static_cast<std::size_t>(s)].lightmapped);
        StaticLighting3D& component = entities[e].entity.ensure<StaticLighting3D>();
        component.lightmap = any ? first[e] + 1 : 0;
        entities[e].entity.modified<StaticLighting3D>();
    }
    if (environment) {
        environment.ensure<SceneEnvironment3D>().baked_lighting = folder.generic_string();
        environment.modified<SceneEnvironment3D>();
    }
    bakes_made.fetch_add(1, std::memory_order_release);
    return result3d(out.stats);
}

} // namespace kin
