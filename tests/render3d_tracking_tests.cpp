#include <cassert>
#include <iostream>
#include <kin/ecs/render3d.hpp>
#include <kin/ecs/scene3d.hpp>
#include <kin/scene/scene_frame3d.hpp>
using namespace kin;

// A rigid-only frame still advances clocks and draws models. It must leave an animator
// alone even when another view or game system has put one on the same entity.
void rigid_frame() {
    kin::EcsWorld world;
    WorldRenderState3D state{world, WorldRenderState3D::without_animation};
    SceneFrame3D frame{world, state, {.animate_properties = nullptr}};
    struct Fake final : IMeshBackend3D {};
    auto model = std::make_shared<Model3D>();
    model->parts.push_back({.mesh = Mesh3D{std::make_shared<Fake>(), 8, 36, {{-1, -1, -1}, {1, 1, 1}}},
                            .transform = Mat4f::translation({1, 0, 0})});
    auto prop =
        world.entity().set(Transform3D{.position = {2, 0, 0}}).set(ModelRenderer3D{.model = model}).set(Animator3D{});
    prop.get_mut<Animator3D>()->events.dropped = 1;
    auto clock = world.entity().set(TimeOfDay3D{.hours = 12, .speed = 3600});
    assert(frame.step(0.25f));
    state.apply_ik();
    Scene3D scene;
    assert(frame.collect(scene));
    assert(clock.get<TimeOfDay3D>()->hours == 12.25f);
    assert(prop.get<Animator3D>()->events.dropped == 1);
    assert(scene.instances().size() == 1 && scene.instances()[0].transform.m[12] == 3);
}

// A retained batch takes in a lightmap given to its copies (a bake made while they are drawn).
void lightmaps() {
    struct Fake final : IMeshBackend3D {};
    const Mesh3D mesh{std::make_shared<Fake>(), 8, 36, {{-1, -1, -1}, {1, 1, 1}}};
    kin::EcsWorld world;
    WorldRenderState3D state{world, WorldRenderState3D::without_animation};
    std::vector<flecs::entity> entities;
    for (u32 i = 0; i < 600; ++i)
        entities.push_back(world.raw()
                               .entity()
                               .set(Transform3D{.position = {f32(i), 0, 0}})
                               .set(MeshRenderer3D{.mesh = mesh})
                               .set(StaticLighting3D{}));
    Scene3D scene;
    for (int frame = 0; frame < 2; ++frame) {
        scene.clear();
        state.propagate_transforms();
        state.collect(scene);
    }
    assert(scene.draws().size() == 1 && scene.draws()[0].batch);
    for (u32 i = 0; i < 600; ++i)
        entities[i].set(StaticLighting3D{.lightmap = i + 1});
    scene.clear();
    state.propagate_transforms();
    state.collect(scene);
    assert(scene.draws().size() == 1 && scene.draws()[0].batch);
    for (const MeshInstance3D& copy : scene.draws()[0].batch.instances())
        assert(copy.lightmap != 0);
}

// A world with lights, an emitter and game components edited every frame keeps its meshes as collected, and collects
// the same scene as a world that collects everything anew.
void tracked_with_lights() {
    struct Fake final : IMeshBackend3D {};
    struct Health {
        int value = 0;
    };
    const Mesh3D mesh{std::make_shared<Fake>(), 8, 36, {{-1, -1, -1}, {1, 1, 1}}};
    const auto play = [&](SceneMutationMode3D mode, u64& reuses) {
        kin::EcsWorld world;
        WorldRenderState3D state{world, WorldRenderState3D::without_animation};
        state.mutation_mode(mode);
        std::vector<flecs::entity> boxes;
        for (u32 i = 0; i < 500; ++i)
            boxes.push_back(
                world.raw().entity().set(Transform3D{.position = {f32(i), 0, 0}}).set(MeshRenderer3D{.mesh = mesh}));
        auto lamp = world.raw().entity().set(Transform3D{}).set(PointLight3D{.radius = 4});
        auto decal = world.raw().entity().set(Transform3D{}).set(DecalRenderer3D{});
        std::vector<std::vector<f32>> seen;
        for (u32 frame = 0; frame < 8; ++frame) {
            lamp.set(PointLight3D{.color = {f32(frame), 1, 1}, .radius = 4});
            boxes[3].set(Health{int(frame)});
            if (frame == 4)
                boxes[7].set(Transform3D{.position = {7, 5, 0}});
            if (frame == 6)
                boxes[9].set(MeshRenderer3D{.mesh = mesh, .tint = Color::rgb(1, 2, 3)});
            Scene3D scene;
            state.propagate_transforms();
            state.collect(scene);
            std::vector<f32> out{f32(scene.lights.points.size()), scene.lights.points[0].color.r,
                                 f32(scene.decals().size())};
            for (const auto& draw : scene.draws())
                for (const auto& copy : draw.batch ? draw.batch.instances().subspan(draw.first, draw.count)
                                                   : scene.instances().subspan(draw.first, draw.count)) {
                    out.insert(out.end(), copy.transform.m, copy.transform.m + 16);
                    out.push_back(f32(copy.tint.r));
                }
            seen.push_back(std::move(out));
        }
        reuses = state.work_stats().collection_reuses;
        return seen;
    };
    u64 reused = 0, anew = 0;
    const auto tracked = play(SceneMutationMode3D::Tracked, reused);
    const auto whole = play(SceneMutationMode3D::Conservative, anew);
    std::cerr << "tracked collection: " << reused << " of 8 frames kept their meshes\n";
    assert(tracked == whole);
    assert(reused >= 5 && anew == 0);
}

int main() {
    rigid_frame();
    tracked_with_lights();
    lightmaps();
    struct Fake final : IMeshBackend3D {};
    const Mesh3D mesh{std::make_shared<Fake>(), 8, 36, {{-1, -1, -1}, {1, 1, 1}}};
    kin::EcsWorld world;
    WorldRenderState3D state{world, WorldRenderState3D::without_animation};
    state.mutation_mode(SceneMutationMode3D::Tracked);
    std::vector<flecs::entity> entities;
    for (u32 i = 0; i < 10000; ++i)
        entities.push_back(
            world.raw().entity().set(Transform3D{.position = {f32(i), 0, 0}}).set(MeshRenderer3D{.mesh = mesh}));
    Scene3D scene;
    state.propagate_transforms();
    state.collect(scene);
    state.reset_work_stats();
    for (int i = 0; i < 4; ++i)
        state.propagate_transforms();
    scene.clear();
    state.collect(scene);
    assert(state.work_stats().transform_visits == 0);
    assert(state.work_stats().collection_visits == 0);
    assert(state.work_stats().collection_reuses == 1);
    Scene3D old;
    state.collect(old);
    const auto old_records = old.draws()[0].batch.instances();
    for (u32 i = 0; i < 100; ++i)
        entities[i].set(Transform3D{.position = {f32(i), 2, 0}});
    state.propagate_transforms();
    assert(state.work_stats().transform_visits == 100);
    assert(state.work_stats().transforms_recomputed == 100);
    scene.clear();
    state.collect(scene);
    assert(state.work_stats().collection_visits == 0 && state.work_stats().collection_updates == 100);
    assert(old_records[0].transform.m[13] == 0);
    assert(scene.draws()[0].batch.instances()[0].transform.m[13] == 2);
    old.clear();
    // Static imported-style model parts share the incremental path and preserve part transforms.
    register_model3d_components(world);
    assert(world.components().find("ModelRenderer3D") && !world.components().find("Animator3D"));
    assert(!world.components().find("PointLight3D") && !world.components().find("SceneEnvironment3D"));
    auto model = std::make_shared<Model3D>();
    model->parts.push_back({.mesh = mesh, .transform = Mat4f::translation({1, 0, 0})});
    model->parts.push_back({.mesh = mesh, .transform = Mat4f::translation({0, 2, 0})});
    auto prop = world.raw().entity().set(Transform3D{}).set(ModelRenderer3D{.model = model});
    scene.clear();
    state.propagate_transforms();
    state.collect(scene);
    state.reset_work_stats();
    assert(world.components().patch_field(kin::EcsEntity{prop}, "Transform3D", "position", Vec3f{0, 5, 0}));
    state.propagate_transforms();
    scene.clear();
    state.collect(scene);
    assert(state.work_stats().collection_visits == 0 && state.work_stats().collection_updates == 2);
    u32 parts = 0;
    for (const auto& draw : scene.draws())
        for (const auto& record : draw.batch.instances())
            if (record.id == u32(prop.id())) {
                assert(record.transform.m[13] == 5 || record.transform.m[13] == 7);
                ++parts;
            }
    assert(parts == 2);
    // Hierarchy changes rebuild topology; an ancestor edit reaches every descendant once.
    auto parent = world.raw().entity().set(Transform3D{.position = {0, 3, 0}});
    entities[0].child_of(parent);
    auto child = world.raw().entity().child_of(entities[0]).set(Transform3D{.position = {0, 4, 0}});
    state.propagate_transforms();
    assert(child.get<WorldTransform3D>()->position().y == 9);
    state.reset_work_stats();
    parent.set(Transform3D{.position = {0, 5, 0}});
    state.propagate_transforms();
    state.propagate_transforms();
    assert(child.get<WorldTransform3D>()->position().y == 11);
    assert(state.work_stats().transform_visits == 3);
    assert(state.work_stats().topology_rebuilds == 0);
    entities[0].remove(flecs::ChildOf, flecs::Wildcard);
    state.propagate_transforms();
    assert(child.get<WorldTransform3D>()->position().y == 6);
    // A raw edit remains supported by the default compatibility path, including derived tampering.
    state.mutation_mode(SceneMutationMode3D::Conservative);
    entities[0].get_mut<Transform3D>()->position.y = 7;
    state.propagate_transforms();
    assert(child.get<WorldTransform3D>()->position().y == 11);
    entities[0].get_mut<WorldTransform3D>()->matrix = Mat4f::translation({0, 500, 0});
    state.propagate_transforms();
    assert(child.get<WorldTransform3D>()->position().y == 11);
    // Independent states have independent queues and callback lifetimes.
    {
        WorldRenderState3D second{world, WorldRenderState3D::without_animation};
        second.mutation_mode(SceneMutationMode3D::Tracked);
        second.propagate_transforms();
    }
    entities[1].set(Transform3D{.position = {0, 20, 0}});
    state.propagate_transforms();
    assert(entities[1].get<WorldTransform3D>()->position().y == 20);
    kin::EcsWorld inherited;
    inherited.raw().component<Transform3D>().add(flecs::OnInstantiate, flecs::Inherit);
    inherited.raw().component<MeshRenderer3D>().add(flecs::OnInstantiate, flecs::Inherit);
    WorldRenderState3D inherited_state{inherited, WorldRenderState3D::without_animation};
    inherited_state.mutation_mode(SceneMutationMode3D::Tracked);
    auto prefab = inherited.raw().prefab().set(Transform3D{.position = {0, 1, 0}});
    prefab.set(MeshRenderer3D{.mesh = mesh});
    auto instance = inherited.raw().entity().is_a(prefab);
    auto another = inherited.raw().entity().is_a(prefab);
    inherited_state.propagate_transforms();
    assert(instance.get<WorldTransform3D>()->position().y == 1);
    Scene3D inherited_scene;
    inherited_state.collect(inherited_scene);
    assert(inherited_scene.draws().size() == 1 && inherited_scene.draws()[0].count == 2);
    prefab.set(Transform3D{.position = {0, 6, 0}});
    inherited_state.propagate_transforms();
    assert(instance.get<WorldTransform3D>()->position().y == 6);
    instance.disable();
    inherited_state.propagate_transforms();
    instance.enable();
    inherited_state.propagate_transforms();
    assert(instance.get<WorldTransform3D>()->position().y == 6);
    // Pending events can outlive a render state whose observer deletion is deferred.
    auto transient = std::make_unique<WorldRenderState3D>(world, WorldRenderState3D::without_animation);
    transient->mutation_mode(SceneMutationMode3D::Tracked);
    transient->propagate_transforms();
    world.raw().defer_begin();
    entities[2].set(Transform3D{.position = {0, 30, 0}});
    transient.reset();
    world.raw().defer_end();
    state.propagate_transforms();
    assert(entities[2].get<WorldTransform3D>()->position().y == 30);
    // Validation reuses both success and failure, including disabled retained emitters.
    kin::EcsWorld particles;
    WorldRenderState3D particle_state{particles, WorldRenderState3D::without_animation};
    particle_state.mutation_mode(SceneMutationMode3D::Tracked);
    auto emitter = particles.raw().entity().set(Transform3D{});
    ParticleEmitter3D config;
    config.system.desc.max_particles = 8;
    emitter.set(config);
    emitter.disable();
    SceneFrame3D frame{
        particles,
        particle_state,
        {.particles = {.emitters = 2, .per_emitter = 16, .total_particles = 32}, .animate_properties = nullptr}};
    assert(frame.after_phase(SystemPhase::Editor, 1.f / 60));
    assert(frame.after_phase(SystemPhase::Editor, 1.f / 60));
    assert(particle_state.work_stats().particle_validation_runs == 1);
    assert(particle_state.work_stats().particle_validation_reuses == 1);
    emitter.get_mut<ParticleEmitter3D>()->system.desc.max_particles = 64;
    emitter.modified<ParticleEmitter3D>();
    assert(!frame.after_phase(SystemPhase::Editor, 1.f / 60));
    assert(!frame.after_phase(SystemPhase::Editor, 1.f / 60));
    assert(particle_state.work_stats().particle_validation_runs == 2);
    emitter.remove<ParticleEmitter3D>();
    assert(frame.after_phase(SystemPhase::Editor, 1.f / 60));
    std::cout << "tracked transforms: static zero visits, sparse 1%, descendants, snapshots, reparenting and raw "
                 "compatibility\n";
}
