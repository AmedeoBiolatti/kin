#include <algorithm>
#include <kin/ecs/scene3d.hpp>
#include <kin/platform/log.hpp>
#include <kin/render3d/baked_lighting3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/color_grading.hpp>
#include <type_traits>

namespace kin {

// What the active environment (the enabled one of the highest priority) asks of the world's models: levels of detail,
// and the lightmap UVs its lighting was baked with, for those that have none of their own.
static std::pair<MeshOptions3D, std::shared_ptr<const LightmapLayouts3D>>
active_model_settings(EcsWorld& world, const std::filesystem::path& content_root) {
    std::pair<MeshOptions3D, std::shared_ptr<const LightmapLayouts3D>> out;
    const SceneEnvironment3D* active = nullptr;
    u64 active_id = 0;
    world.each([&](flecs::entity entity, const SceneEnvironment3D& e) {
        if (e.enabled &&
            (!active || e.priority > active->priority || (e.priority == active->priority && entity.id() < active_id))) {
            active = &e;
            active_id = entity.id();
        }
    });
    if (active && active->lod.enabled) {
        out.first.levels = std::clamp(active->lod_levels, 1u, max_mesh_levels);
        out.first.clusters = active->lod_clusters || active->lod.occlusion.enabled;
    }
    if (active && !active->baked_lighting.empty() && world.raw().count<StaticLighting3D>() > 0)
        out.second = load_lightmap_layouts(content_root / active->baked_lighting);
    return out;
}

// How a model an entity shows is made. What stands still with a lightmap (StaticLighting3D) has lightmap UVs: its
// file's, else laid out.
static MeshOptions3D model_options(const auto& entity, bool skinned, const MeshOptions3D& detail) {
    MeshOptions3D options = skinned ? MeshOptions3D{} : detail;
    if (const auto* baked = entity.template get<StaticLighting3D>(); !skinned && baked && baked->lightmapped)
        options.lightmap_uv = true;
    return options;
}

SceneModels3D scene_models3d(EcsWorld& world, const std::filesystem::path& content_root) {
    const auto [detail, layouts] = active_model_settings(world, content_root);
    SceneModels3D out{{}, layouts};
    const auto add = [&](flecs::entity entity, const std::string& path, bool skinned) {
        const MeshOptions3D options = model_options(entity, skinned, detail);
        if (!path.empty() && std::ranges::none_of(out.models, [&](const SceneModels3D::Model& known) {
                return known.path == path && known.options == options;
            }))
            out.models.push_back({path, options});
    };
    world.each([&](flecs::entity e, const ModelRenderer3D& r) { add(e, r.asset.id, false); });
    world.each([&](flecs::entity e, const SkinnedMeshRenderer3D& r) { add(e, r.asset.id, true); });
    return out;
}

static std::vector<std::string> resolve_render3d_assets_impl(EcsWorld& world, Assets3D& assets,
                                                             ParticleLimits3D particles,
                                                             std::span<const EcsId> selected) {
    std::vector<std::string> diagnostics;
    // Gather before structural copy-on-write changes, so inherited prefab data
    // is never mutated while iterating a query or shared with another instance.
    const auto [detail, layouts] = active_model_settings(world, assets.root());
    assets.renderer().set_lightmap_layouts(layouts);
    struct LayoutsSet {
        Renderer3D& renderer;
        ~LayoutsSet() { renderer.set_lightmap_layouts(nullptr); }
    } layouts_set{assets.renderer()};
    const auto bind = [&]<typename Renderer>(bool skinned) {
        std::vector<EcsEntity> entities;
        if (selected.empty())
            world.each([&](flecs::entity entity, const Renderer&) { entities.emplace_back(entity); });
        else
            for (auto id : selected)
                if (auto e = world.entity_by_id(id); e && e.has<Renderer>())
                    entities.push_back(e);
        std::sort(entities.begin(), entities.end(), [](auto a, auto b) { return a.id() < b.id(); });
        for (auto entity : entities) {
            const auto* original = entity.get<Renderer>();
            if (original->asset.id.empty())
                continue;
            const std::string path = original->asset.id;
            std::string error;
            const MeshOptions3D options = model_options(entity, skinned, detail);
            const u64 missed = assets.renderer().lightmap_layouts_missed();
            auto model = assets.load_model(path, options).value_or({}).shared();
            error = diagnostics3d_text(assets.diagnostics());
            if (assets.renderer().lightmap_layouts_missed() != missed)
                KIN_LOG_WARN_F("render",
                               "3D: a model is not the one the scene's lighting was baked with (changed since, or "
                               "added): its lightmap may be in the wrong places: bake it again",
                               (LogFields{{.name = "model", .value = path}}));
            if (model) {
                const bool has_skin = std::any_of(model->parts.begin(), model->parts.end(), [](const auto& part) {
                    return part.skin >= 0 || part.mesh.skinned();
                });
                if (has_skin != skinned || (skinned && model->skeletons.empty())) {
                    error = skinned ? "SkinnedMeshRenderer requires a skinned model with a skeleton"
                                    : "ModelRenderer3D requires a static model";
                    model.reset();
                }
            }
            if (!model) {
                diagnostics.push_back("entity '" + entity.name() + "' (" + std::to_string(entity.id()) + "), " +
                                      (skinned ? "SkinnedMeshRenderer" : "ModelRenderer3D") + " asset '" + path +
                                      "': " + error);
                continue;
            }
            auto* renderer = entity.get_mut<Renderer>();
            const bool changed_model = renderer->model != model;
            if constexpr (std::is_same_v<Renderer, SkinnedMeshRenderer3D>) {
                if (renderer->model != model) {
                    if (auto* animator = entity.get_mut<Animator3D>()) {
                        animator->player = AnimationPlayer3D{};
                        animator->bound = nullptr;
                        animator->applied.clear();
                        animator->applied_layers.clear();
                        animator->ik_pose = {};
                        animator->ik_world.clear();
                        animator->pose_override = {};
                        for (auto& constraint : animator->ik_constraints) {
                            constraint.current = 0;
                            constraint.target_valid = false;
                            constraint.has_last_target = false;
                            constraint.look_state = {};
                            constraint.foot_state = {};
                            constraint.bend_state = {};
                            constraint.ground_cache.clear();
                            constraint.resolved.clear();
                            constraint.resolved_toes.clear();
                            constraint.resolved_for = nullptr;
                        }
                    }
                }
            }
            entity.get_mut<Renderer>()->model = std::move(model);
            if (changed_model)
                entity.modified<Renderer>();
        }
    };
    bind.operator()<ModelRenderer3D>(false);
    bind.operator()<SkinnedMeshRenderer3D>(true);
    // Mirrors' normal maps (linear data). A failed load keeps the previous map.
    {
        std::vector<EcsEntity> mirrors;
        if (selected.empty())
            world.each([&](flecs::entity entity, const Mirror3D&) { mirrors.emplace_back(entity); });
        else
            for (auto id : selected)
                if (auto e = world.entity_by_id(id); e && e.has<Mirror3D>())
                    mirrors.push_back(e);
        std::sort(mirrors.begin(), mirrors.end(), [](auto a, auto b) { return a.id() < b.id(); });
        for (auto entity : mirrors) {
            const std::string path = entity.get<Mirror3D>()->normal_asset.id;
            if (path.empty() && entity.get<Mirror3D>()->bound_normal.empty())
                continue; // a C++ map, or none
            Texture normal;
            if (!path.empty()) {
                normal = assets.load_texture(path, false, false).value_or({});
                if (!normal) {
                    diagnostics.push_back("entity '" + entity.name() + "' (" + std::to_string(entity.id()) +
                                          "), Mirror3D normal '" + path +
                                          "': " + diagnostics3d_text(assets.diagnostics()));
                    continue;
                }
            }
            auto* mirror = entity.get_mut<Mirror3D>();
            mirror->normal = std::move(normal);
            mirror->bound_normal = path;
            entity.modified<Mirror3D>();
        }
    }
    // The camera effects' pictures (SceneEnvironment3D's grade_lut, grade_lut_to, glow_dirt) and the clouds' coverage
    // map (clouds_weather): loaded when their path changes; a failed load keeps the previous picture; an emptied path
    // clears what a path had set.
    {
        std::vector<EcsEntity> environments;
        if (selected.empty())
            world.each([&](flecs::entity entity, const SceneEnvironment3D&) { environments.emplace_back(entity); });
        else
            for (auto id : selected)
                if (auto e = world.entity_by_id(id); e && e.has<SceneEnvironment3D>())
                    environments.push_back(e);
        std::sort(environments.begin(), environments.end(), [](auto a, auto b) { return a.id() < b.id(); });
        for (auto entity : environments) {
            const SceneEnvironment3D& was = *entity.get<SceneEnvironment3D>();
            if (was.grade_lut.id == was.bound_grade_lut && was.grade_lut_to.id == was.bound_grade_lut_to &&
                was.glow_dirt.id == was.bound_glow_dirt && was.clouds_weather.id == was.bound_clouds_weather)
                continue;
            SceneEnvironment3D settings = was;
            const auto fail = [&](const char* field, const std::string& path, const std::string& why) {
                diagnostics.push_back("entity '" + entity.name() + "' (" + std::to_string(entity.id()) +
                                      "), SceneEnvironment3D " + field + " '" + path + "': " + why);
            };
            const auto look = [&](const ComponentAssetRef& ref, std::string& bound,
                                  std::shared_ptr<const ColorLut>& lut, const char* field) {
                if (ref.id == bound)
                    return;
                if (ref.id.empty()) {
                    lut.reset();
                    bound.clear();
                    return;
                }
                std::string error;
                if (auto loaded = ColorLut::load(assets.root() / ref.id, &error)) {
                    lut = std::make_shared<const ColorLut>(std::move(*loaded));
                    bound = ref.id;
                } else {
                    fail(field, ref.id,
                         error.empty() ? std::string("not a colour look (.cube, or a LUT image)") : error);
                }
            };
            look(settings.grade_lut, settings.bound_grade_lut, settings.camera_effects.grade.lut, "grade_lut");
            look(settings.grade_lut_to, settings.bound_grade_lut_to, settings.camera_effects.grade.lut_to,
                 "grade_lut_to");
            if (settings.glow_dirt.id != settings.bound_glow_dirt) {
                if (settings.glow_dirt.id.empty()) {
                    settings.camera_effects.glow.dirt = {};
                    settings.bound_glow_dirt.clear();
                } else if (Texture dirt = assets.load_texture(settings.glow_dirt.id, false, true).value_or({})) {
                    settings.camera_effects.glow.dirt = std::move(dirt);
                    settings.bound_glow_dirt = settings.glow_dirt.id;
                } else {
                    fail("glow_dirt", settings.glow_dirt.id, diagnostics3d_text(assets.diagnostics()));
                }
            }
            if (settings.clouds_weather.id != settings.bound_clouds_weather) {
                if (settings.clouds_weather.id.empty()) {
                    settings.clouds.weather_map = {};
                    settings.bound_clouds_weather.clear();
                } else if (Texture map = assets.load_texture(settings.clouds_weather.id, false, false).value_or({})) {
                    settings.clouds.weather_map = std::move(map);
                    settings.bound_clouds_weather = settings.clouds_weather.id;
                } else {
                    fail("clouds_weather", settings.clouds_weather.id, diagnostics3d_text(assets.diagnostics()));
                }
            }
            entity.raw().set<SceneEnvironment3D>(std::move(settings));
        }
    }
    auto material_errors = resolve_materials3d_assets(world, assets, selected).diagnostics;
    diagnostics.insert(diagnostics.end(), material_errors.begin(), material_errors.end());
    auto animation_errors = resolve_animator3d_assets(world, assets.root(), selected).diagnostics;
    diagnostics.insert(diagnostics.end(), animation_errors.begin(), animation_errors.end());
    auto effects = resolve_particles3d_assets(world, assets, particles, selected).diagnostics;
    diagnostics.insert(diagnostics.end(), effects.begin(), effects.end());
    auto decals = resolve_decals3d_assets(world, assets, selected).diagnostics;
    diagnostics.insert(diagnostics.end(), decals.begin(), decals.end());
    return diagnostics;
}
Status3D resolve_render3d_assets(EcsWorld& world, Assets3D& assets, ParticleLimits3D particles,
                                 std::span<const EcsId> selected) {
    auto diagnostics = resolve_render3d_assets_impl(world, assets, particles, selected);
    const bool accepted = diagnostics.empty();
    return status3d(accepted, std::move(diagnostics));
}

static std::vector<std::string> resolve_materials3d_assets_impl(EcsWorld& world, Assets3D& assets,
                                                                std::span<const EcsId> selected) {
    std::vector<std::string> diagnostics;
    std::vector<EcsEntity> entities;
    if (selected.empty())
        world.each([&](flecs::entity entity, const ModelMaterials3D&) { entities.emplace_back(entity); });
    else
        for (auto id : selected)
            if (auto e = world.entity_by_id(id); e && e.has<ModelMaterials3D>())
                entities.push_back(e);
    std::ranges::sort(entities, {}, &EcsEntity::id);
    for (auto entity : entities) {
        const auto reference = *entity.get<ModelMaterials3D>(); // COW may move the table
        if (reference.asset.id.empty()) {
            if (reference.binding) {
                entity.get_mut<ModelMaterials3D>()->binding.reset();
                entity.modified<ModelMaterials3D>();
            }
            continue;
        }
        const auto* statics = entity.get<ModelRenderer3D>();
        const auto* skinned = entity.get<SkinnedMeshRenderer3D>();
        std::string error;
        std::shared_ptr<const MaterialBinding3D> binding;
        if (bool(statics) == bool(skinned))
            error = "requires exactly one ModelRenderer3D or SkinnedMeshRenderer";
        else {
            binding =
                assets.load_materials(reference.asset.id, statics ? statics->model : skinned->model, reference.variant)
                    .value_or({})
                    .shared();
            error = diagnostics3d_text(assets.diagnostics());
        }
        if (!binding)
            diagnostics.push_back("entity '" + entity.name() + "', ModelMaterials3D asset '" + reference.asset.id +
                                  "': " + error);
        else if (reference.binding != binding) {
            entity.get_mut<ModelMaterials3D>()->binding = std::move(binding);
            entity.modified<ModelMaterials3D>();
        }
    }
    return diagnostics;
}
Status3D resolve_materials3d_assets(EcsWorld& world, Assets3D& assets, std::span<const EcsId> selected) {
    auto diagnostics = resolve_materials3d_assets_impl(world, assets, selected);
    const bool accepted = diagnostics.empty();
    return status3d(accepted, std::move(diagnostics));
}

} // namespace kin
