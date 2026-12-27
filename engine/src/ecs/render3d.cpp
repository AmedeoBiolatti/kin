#include "../render3d/history3d.hpp"
#include "../scene/scene_identity3d.hpp"
#include "render3d_animation.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>
#include <kin/render3d/material_asset3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <unordered_map>

namespace kin {

// Stable callback storage; observers never capture the movable Flecs table data.
struct WorldRenderState3D::Tracking {
    // Observer entity deletion may be deferred. Their callbacks retain this
    // small liveness token, never a dangling pointer to destroyed state.
    struct Callbacks {
        Tracking* state = nullptr;
    };
    std::shared_ptr<Callbacks> callbacks = std::make_shared<Callbacks>(Callbacks{this});
    struct Node {
        flecs::entity_t id = 0, parent = 0, source = 0;
        u32 parent_index = ~u32{0};
        Transform3D local{};
        Mat4f world{};
        u32 first_child = ~u32{0}, next_sibling = ~u32{0};
        bool dirty = false, collected = false;
    };
    struct Binding {
        u32 bucket = 0, slot = 0, part = ~u32{0}, next = ~u32{0};
    };
    flecs::world_t* world = nullptr;
    SceneMutationMode3D mode = SceneMutationMode3D::Conservative;
    SceneWorkStats3D stats{};
    bool topology = true, collection = false;
    u64 particle_revision = 1;
    std::vector<Node> nodes;
    std::unordered_map<flecs::entity_t, u32> indices;
    std::unordered_map<flecs::entity_t, std::vector<u32>> sources;
    std::vector<flecs::entity_t> pending, changed;
    std::vector<u32> dirty;
    std::unordered_map<flecs::entity_t, Binding> bindings;
    std::vector<Binding> extra_bindings;
    std::vector<flecs::observer> observers;
    ~Tracking() {
        callbacks->state = nullptr;
        for (auto& observer : observers)
            observer.destruct();
    }
};

const MaterialBinding3D* bound_materials3d(flecs::entity entity, const ModelRenderer3D& renderer) {
    const auto* overrides = entity.get<ModelMaterials3D>();
    return overrides && overrides->binding && renderer.model && overrides->binding->model.lock() == renderer.model &&
                   overrides->binding->materials.size() == renderer.model->parts.size()
               ? overrides->binding.get()
               : nullptr;
}

WorldRenderState3D::~WorldRenderState3D() = default;
void WorldRenderState3D::mutation_mode(SceneMutationMode3D mode) {
    if (_tracking->mode != mode) {
        _tracking->mode = mode;
        invalidate();
        if (mode == SceneMutationMode3D::Conservative) {
            auto& t = *_tracking;
            decltype(t.nodes){}.swap(t.nodes);
            decltype(t.indices){}.swap(t.indices);
            decltype(t.sources){}.swap(t.sources);
            decltype(t.bindings){}.swap(t.bindings);
            decltype(t.extra_bindings){}.swap(t.extra_bindings);
            decltype(t.pending){}.swap(t.pending);
            decltype(t.changed){}.swap(t.changed);
            decltype(t.dirty){}.swap(t.dirty);
        }
    }
}
SceneMutationMode3D WorldRenderState3D::mutation_mode() const {
    return _tracking->mode;
}
void WorldRenderState3D::invalidate() {
    _tracking->topology = true;
    _tracking->collection = false;
    ++_tracking->particle_revision;
}
SceneWorkStats3D WorldRenderState3D::work_stats() const {
    auto stats = _tracking->stats;
    // Capacity estimate, including hash nodes/buckets; allocator overhead is not observable here.
    const auto& t = *_tracking;
    stats.tracking_bytes =
        t.nodes.capacity() * sizeof(Tracking::Node) +
        (t.pending.capacity() + t.changed.capacity()) * sizeof(flecs::entity_t) + t.dirty.capacity() * sizeof(u32) +
        t.indices.size() * sizeof(decltype(t.indices)::value_type) + t.indices.bucket_count() * sizeof(void*) +
        t.sources.size() * sizeof(decltype(t.sources)::value_type) + t.sources.bucket_count() * sizeof(void*) +
        t.bindings.size() * sizeof(decltype(t.bindings)::value_type) + t.bindings.bucket_count() * sizeof(void*) +
        t.extra_bindings.capacity() * sizeof(Tracking::Binding);
    for (const auto& [id, uses] : t.sources)
        stats.tracking_bytes += uses.capacity() * sizeof(u32);
    return stats;
}
u64 WorldRenderState3D::particle_configuration_revision() const {
    return _tracking->particle_revision;
}
void WorldRenderState3D::note_particle_validation(bool reused) {
    if (reused)
        ++_tracking->stats.particle_validation_reuses;
    else
        ++_tracking->stats.particle_validation_runs;
}
void WorldRenderState3D::reset_work_stats() {
    _tracking->stats = {};
}

u64 WorldRenderState3D::history_id(flecs::entity entity) const {
    const auto* lease = entity.get<detail::SceneLease3D>();
    const u64 scope = detail::history3d_mix(_history_identity);
    const u64 object = detail::history3d_mix(entity.id() ^ scope);
    const u64 id = lease ? detail::history3d_mix(object ^ lease->instance ^ 0xd6e8feb86659fd93ULL) : object;
    return id ? id : 1;
}

WorldRenderState3D::WorldRenderState3D(flecs::world& world, WithoutAnimation)
    : _tracking(std::make_unique<Tracking>()), _history_identity([] {
          static std::atomic<u64> next{1};
          return next.fetch_add(1, std::memory_order_relaxed);
      }()),
      _transform_observer(world.observer<Transform3D>("add_world_transform_3d")
                              .query_flags(EcsQueryMatchDisabled | EcsQueryMatchPrefab)
                              .event(flecs::OnAdd)
                              .yield_existing()
                              .each([](flecs::entity entity, Transform3D&) { entity.ensure<WorldTransform3D>(); })),
      _transforms(world.query_builder<WorldTransform3D, const Transform3D, const WorldTransform3D>()
                      .term_at(2)
                      .parent()
                      .cascade()
                      .optional()
                      .cached()
                      .build()),
      _meshes(world.query_builder<const WorldTransform3D, const MeshRenderer3D, const RenderTransform3D*>()
                  .cached()
                  .build()),
      _models(
          world.query_builder<const WorldTransform3D, const ModelRenderer3D, const RenderTransform3D*, Animator3D*>()
              .cached()
              .build()),
      _time_of_day(world.query_builder<TimeOfDay3D>().build()),
      _point_lights(
          world.query_builder<const WorldTransform3D, const PointLight3D, const RenderTransform3D*>().build()),
      _spot_lights(world.query_builder<const WorldTransform3D, const SpotLight3D, const RenderTransform3D*>().build()),
      _emitters(world.query_builder<const WorldTransform3D, const ParticleEmitter3D>().build()),
      _decals(world.query_builder<const WorldTransform3D, const DecalRenderer3D, const RenderTransform3D*>().build()),
      _morphs(
          world.query_builder<MorphWeights3D, const SkinnedMeshRenderer3D*, const ModelRenderer3D*, const Animator3D*>()
              .build()),
      _weather(world.query_builder<Weather3D>().build()) {
    world.component<detail::SceneLease3D>();
    // Optional lookups during collection must not lazily register a component
    // while a Flecs table is being iterated, including in non-authored worlds.
    world.component<ModelMaterials3D>();
    world.component<MorphWeights3D>();
    world.component<StaticLighting3D>();
    auto* tracking = _tracking.get();
    tracking->world = world.c_ptr();
    const auto transform_id = world.id<Transform3D>(), world_id = world.id<WorldTransform3D>();
    const auto emitter_id = world.id<ParticleEmitter3D>();
    // What the collected meshes and models are made from: an edit of anything else (a game's own components, a light,
    // an emitter) leaves them as they are.
    const std::array<flecs::id_t, 8> mesh_inputs{
        world_id,
        world.id<MeshRenderer3D>(),
        world.id<ModelRenderer3D>(),
        world.id<ModelMaterials3D>(),
        world.id<MorphWeights3D>(),
        world.id<StaticLighting3D>(),
        world.id<RenderTransform3D>(),
        world.id<detail::SceneLease3D>(),
    };
    const auto structural = [callbacks = tracking->callbacks, transform_id, world_id, emitter_id](flecs::iter& it) {
        while (it.next()) {
            auto* tracking = callbacks->state;
            if (!tracking)
                continue;
            const auto id = it.event_id();
            const bool hierarchy = id.is_pair() && (id.first() == flecs::ChildOf || id.first() == flecs::IsA);
            const bool configuration = id == emitter_id || id == transform_id || id == flecs::Disabled || hierarchy;
            if (configuration)
                ++tracking->particle_revision;
            for (auto row : it) {
                if (hierarchy || id == transform_id || id == world_id || id == flecs::Disabled ||
                    it.entity(row).has<Transform3D>()) {
                    tracking->topology = true;
                    tracking->collection = false;
                    break;
                }
            }
        }
    };
    tracking->observers.push_back(world.observer()
                                      .with(flecs::Wildcard)
                                      .query_flags(EcsQueryMatchDisabled | EcsQueryMatchPrefab)
                                      .event(flecs::OnAdd)
                                      .event(flecs::OnRemove)
                                      .run(structural));
    tracking->observers.push_back(world.observer()
                                      .with(flecs::Wildcard, flecs::Wildcard)
                                      .query_flags(EcsQueryMatchDisabled | EcsQueryMatchPrefab)
                                      .event(flecs::OnAdd)
                                      .event(flecs::OnRemove)
                                      .run(structural));
    tracking->observers.push_back(world.observer()
                                      .with(flecs::Wildcard)
                                      .query_flags(EcsQueryMatchDisabled | EcsQueryMatchPrefab)
                                      .event(flecs::OnSet)
                                      .run([callbacks = tracking->callbacks, transform = transform_id, world_id,
                                            emitter_id, read = mesh_inputs](flecs::iter& it) {
                                          while (it.next()) {
                                              auto* tracking = callbacks->state;
                                              if (!tracking)
                                                  continue;
                                              if (it.event_id() == transform) {
                                                  if (tracking->mode == SceneMutationMode3D::Tracked &&
                                                      !tracking->topology)
                                                      for (auto row : it)
                                                          tracking->pending.push_back(it.entity(row).id());
                                              } else {
                                                  if (it.event_id() == emitter_id)
                                                      ++tracking->particle_revision;
                                                  if (std::ranges::find(read, it.event_id()) != read.end())
                                                      tracking->collection = false;
                                                  // An explicitly edited derived parent may affect children.
                                                  if (it.event_id() == world_id)
                                                      tracking->topology = true;
                                              }
                                          }
                                      }));
}

void WorldRenderState3D::animate(f32 dt) {
    if (_animation)
        std::invoke(_animation->advance, *this, dt);
}

void WorldRenderState3D::apply_ik() {
    if (_animation)
        std::invoke(_animation->solve, *this);
}

std::optional<Mat4f> WorldRenderState3D::draw_placement(flecs::entity entity, const WorldTransform3D& world,
                                                        const RenderTransform3D* presentation) const {
    if (_animation && _animation->active_attachments) {
        auto root = entity;
        for (std::size_t depth = 0; root; ++depth, root = root.parent()) {
            if (depth >= 64)
                return {}; // bounded traversal, also protects malformed graphs
            if (!root.owns<JointAttachment3D>())
                continue;
            const auto* attachment = root.get<JointAttachment3D>();
            if (!attachment->enabled)
                continue;
            if (attachment->_frame != _animation->attachment_frame ||
                attachment->_status != JointAttachmentStatus3D::Ready)
                return {};
            Mat4f relative;
            for (auto child = entity; child != root; child = child.parent()) {
                if (const auto* transform = child.get<Transform3D>())
                    relative = transform->matrix() * relative;
            }
            const auto result = attachment->_placement * relative;
            return Animation::finite_matrix(result) ? std::optional<Mat4f>{result} : std::nullopt;
        }
    }
    if (presentation && presentation->enabled)
        return presentation->matrix;
    return _presentation && *_presentation ? (*_presentation)(entity).value_or(world.matrix) : world.matrix;
}

void WorldRenderState3D::simulate_particles(f64 dt, const Wind3D* wind) {
    // Copy inherited state before simulation, outside the query: a structural
    // change can move Flecs tables and invalidate their component pointers.
    std::vector<EcsEntity> entities;
    _emitters.each([&](flecs::entity entity, const WorldTransform3D&, const ParticleEmitter3D&) {
        if (!entity.owns<ParticleEmitter3D>())
            entities.emplace_back(entity);
    });
    for (auto entity : entities)
        entity.get_mut<ParticleEmitter3D>();
    _emitters.each([&](flecs::entity entity, const WorldTransform3D& world, const ParticleEmitter3D&) {
        auto* emitter = entity.get_mut<ParticleEmitter3D>(); // all owned now, no structural change
        emitter->system.transform = world.matrix;
        const bool native_emitting = emitter->system.emitting;
        emitter->system.emitting = native_emitting && emitter->enabled && emitter->emitting;
        emitter->system.update(dt, wind, ParticleMotion3D::Capture);
        emitter->system.emitting = native_emitting;
    });
}

void WorldRenderState3D::advance_weather(f64 dt) {
    _weather.each([dt](Weather3D& weather) { weather.time += dt; });
}

bool WorldRenderState3D::apply_weather(Scene3D& scene, const Fog3D& base_fog) const {
    bool applied = false;
    _weather.each([&](Weather3D& weather) {
        if (!applied) {
            scene.weather = weather;
            weather.apply(scene.lights, scene.fog, base_fog);
            applied = true;
        }
    });
    return applied;
}

void WorldRenderState3D::advance_time_of_day(f32 dt) {
    _time_of_day.each([dt](TimeOfDay3D& time) { kin::advance(time, dt); });
}

bool WorldRenderState3D::apply_time_of_day(Scene3D& scene) const {
    bool applied = false;
    _time_of_day.each([&](TimeOfDay3D& time) {
        if (!applied) {
            kin::apply(time, scene.lights, scene.sky, scene.fog);
            applied = true;
        }
    });
    return applied;
}

void WorldRenderState3D::propagate_transforms() {
    ++_epoch;
    auto& t = *_tracking;
    ++t.stats.transform_flushes;
    if (t.mode == SceneMutationMode3D::Conservative) {
        // Preserve the original tight table loops. A value cache increased the
        // cost of this compatibility scan; sparse tracking is an explicit choice.
        _transforms.run([&](flecs::iter& it) {
            while (it.next()) {
                const auto self = it.field<WorldTransform3D>(0);
                const auto local = it.field<const Transform3D>(1);
                const bool own_local = it.is_self(1);
                t.stats.transform_visits += it.count();
                t.stats.transforms_recomputed += it.count();
                if (!it.is_set(2)) {
                    if (own_local)
                        for (auto row : it)
                            self[row].matrix = local[row].matrix();
                    else {
                        const Mat4f matrix = local[0].matrix();
                        for (auto row : it)
                            self[row].matrix = matrix;
                    }
                    continue;
                }
                const Mat4f parent = it.field<const WorldTransform3D>(2)[0].matrix;
                if (own_local)
                    for (auto row : it)
                        self[row].matrix = parent * local[row].matrix();
                else {
                    const Mat4f matrix = parent * local[0].matrix();
                    for (auto row : it)
                        self[row].matrix = matrix;
                }
            }
        });
        return;
    }

    const bool rebuild = t.topology;
    if (rebuild) {
        t.nodes.clear();
        t.indices.clear();
        t.sources.clear();
        t.changed.clear();
        t.bindings.clear();
        t.extra_bindings.clear();
        t.collection = false;
        ++t.stats.topology_rebuilds;
        _transforms.run([&](flecs::iter& it) {
            while (it.next()) {
                const auto local = it.field<const Transform3D>(1);
                for (auto row : it) {
                    const u32 index = static_cast<u32>(t.nodes.size());
                    const auto id = it.entity(row).id();
                    const auto parent = it.is_set(2) ? it.src(2).id() : 0;
                    const auto source = it.is_self(1) ? id : it.src(1).id();
                    t.indices.emplace(id, index);
                    if (source != id)
                        t.sources[source].push_back(index);
                    t.nodes.push_back(
                        {.id = id, .parent = parent, .source = source, .local = local[it.is_self(1) ? row : 0]});
                    if (auto p = t.indices.find(parent); p != t.indices.end()) {
                        t.nodes.back().next_sibling = t.nodes[p->second].first_child;
                        t.nodes[p->second].first_child = index;
                        t.nodes.back().parent_index = p->second;
                    }
                }
            }
        });
        t.topology = false;
    }
    const auto update = [&](u32 index, const Transform3D* local, WorldTransform3D* world, const Mat4f& parent) {
        auto& node = t.nodes[index];
        if (!world || !local) {
            t.topology = true;
            t.collection = false;
            return;
        }
        ++t.stats.transform_visits;
        const bool same_local = local->position == node.local.position && local->rotation == node.local.rotation &&
                                local->scale == node.local.scale;
        const bool parent_changed = node.parent_index != ~u32{0} && t.nodes[node.parent_index].dirty;
        // External derived parents are uncommon and deliberately conservative.
        const bool external_parent = node.parent && node.parent_index == ~u32{0};
        if (rebuild || !same_local || parent_changed || external_parent || world->matrix != node.world) {
            const Mat4f result = parent * local->matrix();
            node.dirty = result != node.world || rebuild;
            world->matrix = result;
            node.world = result;
            node.local = *local;
            ++t.stats.transforms_recomputed;
            if (node.dirty && !node.collected) {
                t.changed.push_back(node.id);
                node.collected = true;
            }
        } else {
            node.dirty = false;
            ++t.stats.transforms_reused;
        }
    };
    if (rebuild) {
        u32 index = 0;
        _transforms.run([&](flecs::iter& it) {
            while (it.next()) {
                auto worlds = it.field<WorldTransform3D>(0);
                const auto locals = it.field<const Transform3D>(1);
                const Mat4f parent = it.is_set(2) ? it.field<const WorldTransform3D>(2)[0].matrix : Mat4f{};
                for (auto row : it)
                    update(index++, &locals[it.is_self(1) ? row : 0], &worlds[row], parent);
            }
        });
    } else {
        t.dirty.clear();
        const auto mark = [&](u32 index) {
            if (!t.nodes[index].dirty) {
                t.nodes[index].dirty = true;
                t.dirty.push_back(index);
            }
        };
        for (auto id : t.pending) {
            if (auto node = t.indices.find(id); node != t.indices.end())
                mark(node->second);
            if (auto uses = t.sources.find(id); uses != t.sources.end())
                for (auto index : uses->second)
                    mark(index);
        }
        for (std::size_t i = 0; i < t.dirty.size(); ++i)
            for (u32 child = t.nodes[t.dirty[i]].first_child; child != ~u32{0}; child = t.nodes[child].next_sibling)
                mark(child);
        std::sort(t.dirty.begin(), t.dirty.end());
        for (auto index : t.dirty) {
            t.nodes[index].dirty = false;
            flecs::entity entity(t.world, t.nodes[index].id);
            const auto* parent =
                t.nodes[index].parent ? flecs::entity(t.world, t.nodes[index].parent).get<WorldTransform3D>() : nullptr;
            update(index, entity.get<Transform3D>(), entity.get_mut<WorldTransform3D>(),
                   parent ? parent->matrix : Mat4f{});
        }
    }
    // Retain only the changed IDs for collection, not transient dependency marks.
    if (rebuild) {
        for (auto& node : t.nodes)
            node.dirty = false;
    } else {
        for (auto index : t.dirty)
            t.nodes[index].dirty = false;
    }
    t.pending.clear();
}

void WorldRenderState3D::clear_collection_cache() {
    _tracking->collection = false;
    _tracking->bindings.clear();
    _tracking->extra_bindings.clear();
    _buckets.clear();
    _bucket_lookup.clear();
    _bucket_lookup_dirty = false;
}

// A collection's retention policy is separate from gathering mesh/model instances.
struct WorldRenderState3D::RetainedBudget {
    static constexpr std::size_t record_budget = 16 * 1024 * 1024;
    static constexpr std::size_t min_records = 256, max_batches = 128, group_size = 256;
    std::size_t bytes = 0, batches = 0;
};

bool WorldRenderState3D::Bucket::eligible(const RetainedBudget& budget) const {
    const std::size_t bytes = instances.size() * sizeof(MeshInstance3D);
    const std::size_t minimum = batch || spare ? RetainedBudget::min_records / 2 : RetainedBudget::min_records;
    return instances.size() >= minimum && !mesh.skinned() &&
           (material.blend == Blend3D::Opaque || material.blend == Blend3D::Mask) && !material.wireframe &&
           !material.shader.backend() && budget.batches < RetainedBudget::max_batches &&
           bytes <= RetainedBudget::record_budget - budget.bytes;
}

void WorldRenderState3D::Bucket::rebuild() {
    std::vector<InstanceGroup3D> groups;
    // Consecutive source ranges preserve draw order. Bounds follow edits;
    // no spatial sorting, duplicate world or caller-maintained boxes.
    if (instances.size() >= 2 * RetainedBudget::group_size) {
        groups.reserve((instances.size() + RetainedBudget::group_size - 1) / RetainedBudget::group_size);
        for (std::size_t first = 0; first < instances.size(); first += RetainedBudget::group_size)
            groups.push_back({static_cast<u32>(first),
                              static_cast<u32>(std::min(RetainedBudget::group_size, instances.size() - first))});
    }
    batch = InstanceBatch3D::create(mesh, instances, std::move(groups)).value_or({});
}

void WorldRenderState3D::Bucket::retain(RetainedBudget& budget) {
    const std::size_t bytes = instances.size() * sizeof(MeshInstance3D);
    const bool spare_usable =
        spare && spare.instances().size() == instances.size() && spare.lifetime().use_count() == 1;
    if (spare_usable && (!batch || batch.instances().size() != instances.size() || batch.lifetime().use_count() > 1))
        std::swap(batch, spare);
    if (!batch || batch.instances().size() != instances.size()) {
        std::swap(batch, spare);
        rebuild();
    } else {
        const auto previous = batch.instances();
        const bool shared = batch.lifetime().use_count() > 1;
        const auto changed = [&](std::size_t i) {
            const auto& a = previous[i];
            const auto& b = instances[i];
            return a.tint != b.tint || a.id != b.id || a.history_id != b.history_id || a.lightmap != b.lightmap ||
                   std::memcmp(a.transform.m, b.transform.m, sizeof(a.transform.m)) != 0;
        };
        for (std::size_t i = 0; i < previous.size();) {
            if (!changed(i)) {
                ++i;
                continue;
            }
            // A separately collected scene must keep its snapshot. The usual
            // clear/collect/render loop owns no old handle and edits in place.
            if (shared) {
                std::swap(batch, spare);
                rebuild();
                break;
            }
            const std::size_t first = i++;
            while (i < previous.size() && changed(i))
                ++i;
            if (!batch.update(static_cast<u32>(first),
                              std::span<const MeshInstance3D>(instances).subspan(first, i - first))) {
                rebuild();
                break;
            }
        }
    }
    budget.bytes += bytes;
    ++budget.batches;
    const auto spare_bytes = spare.instances().size_bytes();
    if (spare && budget.batches < RetainedBudget::max_batches &&
        spare_bytes <= RetainedBudget::record_budget - budget.bytes) {
        budget.bytes += spare_bytes;
        ++budget.batches;
    } else {
        spare = {};
    }
}

void WorldRenderState3D::apply_morphs(Renderer3D& renderer) {
    // (Each entity's own meshes: weights still shared with a prefab are copied down first, as animate does.)
    std::vector<EcsEntity> shared;
    _morphs.each([&](flecs::entity entity, MorphWeights3D&, const SkinnedMeshRenderer3D*, const ModelRenderer3D*,
                     const Animator3D*) {
        if (!entity.owns<MorphWeights3D>())
            shared.emplace_back(entity);
    });
    for (EcsEntity& entity : shared)
        entity.get_mut<MorphWeights3D>();
    _morphs.each([&](flecs::entity entity, MorphWeights3D& m, const SkinnedMeshRenderer3D* skinned,
                     const ModelRenderer3D* rigid, const Animator3D* animator) {
        const std::shared_ptr<const Model3D>* model = skinned && skinned->model ? &skinned->model
                                                      : rigid && rigid->model   ? &rigid->model
                                                                                : nullptr;
        if (!model) {
            m.meshes.clear();
            m.made_for.reset();
            return;
        }
        const Model3D& parts = **model;
        const bool same = !m.made_for.expired() && !m.made_for.owner_before(*model) &&
                          !model->owner_before(m.made_for) && m.made_by == entity.id();
        if (!same || m.meshes.size() != parts.parts.size()) {
            // Copies of the parts with targets, once a model: the model's meshes are every entity's.
            m.meshes.assign(parts.parts.size(), Mesh3D{});
            for (std::size_t i = 0; i < parts.parts.size(); ++i)
                if (parts.parts[i].mesh.morph_target_count() > 0)
                    m.meshes[i] = renderer.copy_mesh(parts.parts[i].mesh).value_or({});
            m.made_for = *model;
            m.made_by = entity.id();
        }
        // The clips' weights, by part, where the animator plays this model.
        const auto* clips = _animation && animator && m.animated && animator->bound_to(*model)
                                ? &animator->player.morph_weights()
                                : nullptr;
        for (std::size_t i = 0; i < m.meshes.size(); ++i) {
            const Mesh3D& copy = m.meshes[i];
            const MeshMorphs3D* made = parts.parts[i].mesh.morphs().get();
            if (!copy || !made)
                continue;
            const auto& targets = made->source->morph_targets;
            _morph_scratch = made->source->morph_weights;
            _morph_scratch.resize(targets.size(), 0.0f);
            if (clips && i < clips->size() && (*clips)[i].size() == targets.size())
                _morph_scratch = (*clips)[i];
            for (const MorphWeight3D& w : m.weights)
                for (std::size_t t = 0; t < targets.size(); ++t)
                    if (targets[t].name == w.target)
                        _morph_scratch[t] = w.weight;
            for (f32& w : _morph_scratch)
                w = std::isfinite(w) ? std::clamp(w, -1.0f, 1.0f) : 0.0f;
            (void)renderer.set_morph_weights(copy, _morph_scratch);
        }
    });
}

void WorldRenderState3D::collect(Scene3D& scene, const Presentation3D& presentation, const PosePresentation3D& poses,
                                 const IKPresentation3D& ik, f32 alpha) {
    struct AlphaGuard {
        f32& value;
        ~AlphaGuard() { value = 1.0f; }
    } alpha_guard{_alpha};
    _alpha = alpha;
    struct Guard {
        const Presentation3D*& value;
        ~Guard() { value = nullptr; }
    } guard{_presentation};
    _presentation = &presentation;
    struct PoseGuard {
        const PosePresentation3D*& value;
        ~PoseGuard() { value = nullptr; }
    } pose_guard{_pose_presentation};
    _pose_presentation = &poses;
    struct IKGuard {
        const IKPresentation3D*& value;
        ~IKGuard() { value = nullptr; }
    } ik_guard{_ik_presentation};
    _ik_presentation = &ik;
    // What is collected every time, after the meshes: lights, particles, characters, decals.
    const auto collect_live = [&] {
        // Lights (P3b): the entity's place, and for a spot its -Z axis; the entity's id names the light across frames.
        _point_lights.each([&](flecs::entity entity, const WorldTransform3D& world, const PointLight3D& light,
                               const RenderTransform3D* presentation) {
            const auto matrix = draw_placement(entity, world, presentation);
            if (!matrix)
                return;
            const WorldTransform3D placement{*matrix};
            if (light.enabled) {
                scene.add_point_light({.position = placement.position(),
                                       .color = light.color,
                                       .radius = light.radius,
                                       .size = light.size,
                                       .volumetric = light.volumetric,
                                       .shadow_enabled = light.shadow_enabled,
                                       .shadow_resolution = light.shadow_resolution,
                                       .shadow_bias = light.shadow_bias,
                                       .shadow_normal_offset = light.shadow_normal_offset,
                                       .shadow_near_plane = light.shadow_near_plane,
                                       .shadow_distance = light.shadow_distance,
                                       .shadow_softness = light.shadow_softness,
                                       .id = static_cast<u32>(entity.id() & 0xFFFFFFFFu),
                                       .bake = light.bake});
            }
        });
        _spot_lights.each([&](flecs::entity entity, const WorldTransform3D& world, const SpotLight3D& light,
                              const RenderTransform3D* presentation) {
            const auto matrix = draw_placement(entity, world, presentation);
            if (!matrix)
                return;
            const WorldTransform3D placement{*matrix};
            if (light.enabled) {
                const Vec3f axis = placement.matrix.apply_vector({0.0f, 0.0f, -1.0f});
                scene.add_spot_light(
                    {.position = placement.position(),
                     .direction = length_squared(axis) > 0.0f ? normalize(axis) : Vec3f{0.0f, -1.0f, 0.0f},
                     .color = light.color,
                     .radius = light.radius,
                     .size = light.size,
                     .inner_angle = light.inner_angle,
                     .outer_angle = light.outer_angle,
                     .volumetric = light.volumetric,
                     .shadow_enabled = light.shadow_enabled,
                     .shadow_resolution = light.shadow_resolution,
                     .shadow_bias = light.shadow_bias,
                     .shadow_normal_offset = light.shadow_normal_offset,
                     .shadow_near_plane = light.shadow_near_plane,
                     .shadow_distance = light.shadow_distance,
                     .shadow_softness = light.shadow_softness,
                     .id = static_cast<u32>(entity.id() & 0xFFFFFFFFu),
                     .bake = light.bake});
            }
        });
        // Particles (P3c): each enabled emitter's live particles, as a batch with its desc's look.
        _emitters.each([&](flecs::entity entity, const WorldTransform3D& world, const ParticleEmitter3D& emitter) {
            if (!draw_placement(entity, world, nullptr))
                return;
            if (emitter.enabled && emitter.system.count() > 0) {
                if (alpha >= 1) {
                    (void)scene.draw_particles(emitter.system, history_id(entity));
                    return;
                }
                _particle_sprites.clear();
                emitter.system.sprites(_particle_sprites, alpha);
                (void)scene.draw_particles(emitter.system.desc.look, _particle_sprites, history_id(entity));
            }
        });
        if (_animation)
            std::invoke(_animation->collect, *this, scene);
        // Decals (Scene3D::draw_decal): the entity's space scaled by the box's size.
        _decals.each([&](flecs::entity entity, const WorldTransform3D& world, const DecalRenderer3D& renderer,
                         const RenderTransform3D* presentation) {
            if (!renderer.visible)
                return;
            const auto placement = draw_placement(entity, world, presentation);
            if (!placement)
                return;
            Decal3D decal = renderer.decal;
            decal.transform = *placement * Mat4f::scaling(renderer.size);
            (void)scene.draw_decal(decal);
        });
    };
    auto& tracking = *_tracking;
    const bool tracked = tracking.mode == SceneMutationMode3D::Tracked;
    // (What moves by itself, the lights, the emitters, the characters and the decals, is collected every time: only the
    // meshes and models standing as they were are kept. An animated model is no such thing: live_models.)
    const bool simple = tracked && !presentation && (!_animation || _animation->attachments.count() == 0);
    if (simple && tracking.collection && !tracking.topology) {
        std::unordered_map<u32, std::vector<u32>> edits;
        for (auto id : tracking.changed) {
            auto binding = tracking.bindings.find(id);
            if (binding == tracking.bindings.end())
                continue;
            flecs::entity entity(tracking.world, id);
            const auto* world = entity.get<WorldTransform3D>();
            const auto placement = draw_placement(entity, *world, entity.get<RenderTransform3D>());
            if (!placement) {
                tracking.collection = false;
                break;
            }
            const auto* record = &binding->second;
            const auto* model =
                record->part == ~u32{0} && record->next == ~u32{0} ? nullptr : entity.get<ModelRenderer3D>();
            while (record) {
                if (record->part != ~u32{0} &&
                    (!model || !model->model || record->part >= model->model->parts.size())) {
                    tracking.collection = false;
                    break;
                }
                auto& bucket = _buckets[record->bucket];
                bucket.instances[record->slot].transform =
                    record->part == ~u32{0} ? *placement : *placement * model->model->parts[record->part].transform;
                edits[record->bucket].push_back(record->slot);
                ++tracking.stats.collection_updates;
                record = record->next == ~u32{0} ? nullptr : &tracking.extra_bindings[record->next];
            }
            if (!tracking.collection)
                break;
        }
        if (tracking.collection) {
            for (auto& [index, slots] : edits) {
                auto& bucket = _buckets[index];
                if (!bucket.batch)
                    continue;
                if (bucket.batch.lifetime().use_count() > 1) {
                    std::swap(bucket.batch, bucket.spare);
                    bucket.rebuild();
                    continue;
                }
                std::sort(slots.begin(), slots.end());
                for (std::size_t i = 0; i < slots.size();) {
                    const u32 first = slots[i++];
                    u32 end = first + 1;
                    while (i < slots.size() && slots[i] == end) {
                        ++end;
                        ++i;
                    }
                    if (!bucket.batch.update(
                            first, std::span<const MeshInstance3D>(bucket.instances).subspan(first, end - first)))
                        bucket.rebuild();
                }
            }
            for (auto& bucket : _buckets) {
                if (bucket.batch)
                    (void)scene.draw_instanced(bucket.batch, bucket.material);
                else
                    (void)scene.draw_instanced(bucket.mesh, bucket.instances, bucket.material);
            }
            for (auto id : tracking.changed)
                tracking.nodes[tracking.indices.at(id)].collected = false;
            tracking.changed.clear();
            ++tracking.stats.collection_reuses;
            collect_live();
            return;
        }
    }
    ++tracking.stats.collection_fallbacks;
    tracking.collection = false;
    tracking.bindings.clear();
    tracking.extra_bindings.clear();
    if (_animation)
        std::invoke(_animation->prepare, *this);
    auto& by_mesh = _bucket_lookup;
    if (_bucket_lookup_dirty) {
        by_mesh.clear();
        for (std::size_t i = 0; i < _buckets.size(); ++i)
            by_mesh[_buckets[i].mesh.backend().get()].push_back(i);
        _bucket_lookup_dirty = false;
    }
    const auto bucket_for = [&](const Mesh3D& mesh, const Material3D& material) -> Bucket& {
        auto& candidates = by_mesh[mesh.backend().get()];
        for (const auto index : candidates)
            if (_buckets[index].material == material)
                return _buckets[index];
        candidates.push_back(_buckets.size());
        return _buckets.emplace_back(Bucket{mesh, material, {}, {}});
    };
    const auto bind = [&](flecs::entity_t id, Bucket& bucket, u32 part = ~u32{0}) {
        if (!simple)
            return;
        Tracking::Binding record{static_cast<u32>(&bucket - _buckets.data()), static_cast<u32>(bucket.instances.size()),
                                 part};
        auto [entry, inserted] = tracking.bindings.try_emplace(id, record);
        if (!inserted) {
            record.next = entry->second.next;
            entry->second.next = static_cast<u32>(tracking.extra_bindings.size());
            tracking.extra_bindings.push_back(record);
        }
    };
    for (Bucket& bucket : _buckets) {
        bucket.instances.clear();
    }
    bool live_models = false; // one is animated or morphed: its parts move by themselves
    _meshes.run([&](flecs::iter& it) {
        while (it.next()) {
            const auto world = it.field<const WorldTransform3D>(0);
            const auto renderers = it.field<const MeshRenderer3D>(1);
            const auto presentation = it.field<const RenderTransform3D>(2);
            const bool own_world = it.is_self(0), own_renderer = it.is_self(1), own_presentation = it.is_self(2);
            // (Baked lighting: a static entity's lightmap placement, StaticLighting3D::lightmap.)
            const bool baked_table = it.table().has<StaticLighting3D>();
            Bucket* last = nullptr; // entities of a table mostly share a mesh
            for (const auto i : it) {
                ++tracking.stats.collection_visits;
                const MeshRenderer3D& r = renderers[own_renderer ? i : 0];
                if (!r.visible || !r.mesh.valid()) {
                    continue;
                }
                const auto placement = draw_placement(it.entity(i), world[own_world ? i : 0],
                                                      it.is_set(2) ? &presentation[own_presentation ? i : 0] : nullptr);
                if (!placement)
                    continue;
                if (!last || !(last->mesh == r.mesh) || !(last->material == r.material)) {
                    last = &bucket_for(r.mesh, r.material);
                }
                // Picking retains the low entity index; history includes generation, scope and lease.
                bind(it.entity(i).id(), *last);
                const StaticLighting3D* baked = baked_table ? it.entity(i).get<StaticLighting3D>() : nullptr;
                last->instances.push_back({*placement, r.tint, r.id ? r.id : u32(it.entity(i).id() & 0xFFFFFFFFu),
                                           history_id(it.entity(i)),
                                           baked && baked->lightmapped ? baked->lightmap : 0u});
            }
        }
    });
    _models.each([&](flecs::entity entity, const WorldTransform3D& world, const ModelRenderer3D& renderer,
                     const RenderTransform3D* presentation, Animator3D* animator) {
        ++tracking.stats.collection_visits;
        if (!renderer.visible || !renderer.model)
            return;
        const auto placement = draw_placement(entity, world, presentation);
        if (!placement)
            return;
        const u32 id = renderer.id ? renderer.id : u32(entity.id() & 0xFFFFFFFFu);
        const auto* baked = entity.get<StaticLighting3D>();
        const u32 lightmap = baked && baked->lightmapped ? baked->lightmap : 0u; // its first part's
        const auto* binding = bound_materials3d(entity, renderer);
        const Model3D& model = *renderer.model;
        std::span<const Mat4f> nodes;
        if (_animation && animator)
            nodes = std::invoke(_animation->nodes, *this, entity, world, renderer, *animator, *placement);
        // The entity's own copies of the parts with morph targets (MorphWeights3D, made by apply_morphs).
        const auto* morphs = entity.get<MorphWeights3D>();
        live_models = live_models || (_animation && animator) || morphs;
        const bool own_meshes = morphs && morphs->meshes.size() == model.parts.size() &&
                                morphs->made_by == entity.id() && !morphs->made_for.owner_before(renderer.model) &&
                                !renderer.model.owner_before(morphs->made_for);
        for (size_t index = 0; index < model.parts.size(); ++index) {
            const auto& part = model.parts[index];
            const auto& material = binding ? binding->materials[index] : part.material;
            if (!part.mesh || part.mesh.skinned() || part.skin >= 0)
                continue;
            const Mesh3D& mesh = own_meshes && morphs->meshes[index] ? morphs->meshes[index] : part.mesh;
            auto& bucket = bucket_for(mesh, material);
            bind(entity.id(), bucket, static_cast<u32>(index));
            bucket.instances.push_back(
                {*placement * (nodes.empty() ? part.transform : model.part_transform(index, nodes)), renderer.tint, id,
                 detail::part_history3d(history_id(entity), index),
                 lightmap ? lightmap + static_cast<u32>(index) : 0u});
        }
    });
    const bool empty_buckets =
        std::any_of(_buckets.begin(), _buckets.end(), [](const Bucket& b) { return b.instances.empty(); });
    tracking.collection = simple && !empty_buckets && !live_models;
    for (auto id : tracking.changed)
        if (auto found = tracking.indices.find(id); found != tracking.indices.end())
            tracking.nodes[found->second].collected = false;
    tracking.changed.clear();
    // A bucket is a reuse aid for live draws, never a resident asset cache.
    if (std::erase_if(_buckets, [](const Bucket& bucket) { return bucket.instances.empty(); }))
        _bucket_lookup_dirty = true;
    RetainedBudget budget;
    for (Bucket& bucket : _buckets) {
        if (!bucket.eligible(budget)) {
            bucket.batch = {};
            bucket.spare = {};
            (void)scene.draw_instanced(bucket.mesh, bucket.instances, bucket.material);
            continue;
        }
        bucket.retain(budget);
        (void)scene.draw_instanced(bucket.batch, bucket.material);
    }
    collect_live();
    // Meshes no longer drawn are let go.
    if (std::erase_if(_buckets, [](const Bucket& bucket) { return bucket.instances.empty(); }))
        _bucket_lookup_dirty = true;
}

} // namespace kin
