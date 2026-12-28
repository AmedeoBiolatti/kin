#include "gpu_visibility3d.hpp"

#include "gpu_device.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_material3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"
#include "gpu_shadow_cull.hpp"
#include "gpu_sphere_cull4.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <kin/core/jobs.hpp>
#include <kin/renderer/color.hpp>
#include <limits>
#include <numeric>
#include <optional>
#include <utility>

namespace kin::gpu {

namespace {

// A box containing every copy's culling sphere. A margin makes both rejection and
// full acceptance conservative at plane boundaries despite float rounding.
u8 box_relation(const GpuFrustum& f, const Bounds3D& b) {
    const Vec3f c = b.center(), h = b.size() * 0.5f;
    const f32 margin = 1e-5f * (1 + std::max({std::abs(c.x), std::abs(c.y), std::abs(c.z), h.x, h.y, h.z}));
    if (!std::isfinite(margin) || !std::isfinite(c.x) || !std::isfinite(c.y) || !std::isfinite(c.z))
        return 1;
    bool inside = true;
    for (u32 k = 0; k < f.count; ++k) {
        const Vec4f& p = f.planes[k];
        const f32 d = p.x * c.x + p.y * c.y + p.z * c.z + p.w;
        const f32 r = std::abs(p.x) * h.x + std::abs(p.y) * h.y + std::abs(p.z) * h.z;
        if (d + r < -margin)
            return 0;
        if (d - r <= margin)
            inside = false;
    }
    return inside ? 2 : 1;
}
bool box_misses_sphere(const Bounds3D& b, Vec3f centre, f32 radius) {
    const Vec3f nearest{std::clamp(centre.x, b.min.x, b.max.x), std::clamp(centre.y, b.min.y, b.max.y),
                        std::clamp(centre.z, b.min.z, b.max.z)};
    const Vec3f d = nearest - centre;
    const f32 margin = 1e-5f * (1 + radius + std::max({std::abs(centre.x), std::abs(centre.y), std::abs(centre.z)}));
    return dot(d, d) > (radius + margin) * (radius + margin);
}

LodView lod_view_of(const Lod3D& lod, const RenderDebugOptions3D& debug, const Camera3D& camera, f32 viewport_height) {
    LodView v;
    v.on = lod.enabled;
    v.force = debug.force_level;
    v.orthographic = camera.projection == Projection3D::Orthographic;
    v.pixels = std::max(lod.error_pixels, 0.0f) / std::max(lod.bias, 1e-3f);
    v.per_unit = v.orthographic ? viewport_height / std::max(camera.height, 1e-6f)
                                : 0.5f * viewport_height / std::tan(0.5f * camera.fov * (3.14159265358979f / 180.0f));
    if (camera.windowed() && camera.window.h > 0.0f)
        v.per_unit /= camera.window.h; // a window's pixels are denser than the frame's
    v.eye = camera.position;
    v.forward = camera.forward();
    return v;
}

// The coarsest of a mesh's `levels` whose error, `scale` times the mesh's own, spans no more than the allowed
// pixels at the copy's bounding sphere (`c`, `r`): the sphere's nearest point to the camera, so a big mesh with a
// part close to it is drawn finely whole. Levels' errors rise with the level.
u32 lod_level(const LodView& v, const GpuMesh3D& mesh, u32 levels, Vec3f c, f32 r, f32 scale) {
    if (v.force >= 0) {
        return std::min<u32>(static_cast<u32>(v.force), levels - 1);
    }
    f32 distance = 1.0f;
    if (!v.orthographic) {
        const Vec3f to = c - v.eye;
        const f32 depth = dot(to, v.forward);
        // Wholly behind the camera (a shadow caster): its distance; astride its plane: as near as can be.
        distance = depth > r ? depth - r : depth < -r ? std::max(length(to) - r, 0.0f) : 0.0f;
    }
    // pixels = error * scale * per_unit / distance, at most `v.pixels`.
    const f32 reach = v.pixels * (v.orthographic ? 1.0f : distance);
    const f32 k = scale * v.per_unit;
    for (u32 l = levels - 1; l > 0; --l) {
        if (mesh.levels[l].error * k <= reach) {
            return l;
        }
    }
    return 0;
}

} // namespace

bool GpuRenderer3D::preparation_live(u64 frame) const {
    return frame == _owner->_frame_serial;
}
bool GpuPreparedScene3D::valid() const {
    if (!device || !*device || !owner || !owner->preparation_live(frame))
        return false;
    for (const auto& source : sources) {
        if (!source.scene)
            continue;
        const auto stamp = source.lifetime.lock();
        if (!stamp || *stamp != source.identity || source.scene->draw_identity() != source.identity ||
            source.scene->draw_revision() != source.revision || source.scene->pose_revision() != source.pose ||
            !source.scene->diagnostics().empty())
            return false;
    }
    if (sources[0].scene->overlay_if_any() != sources[1].scene)
        return false;
    for (const auto& batch : batches)
        if (batch.batch->revision() != batch.revision)
            return false;
    return true;
}
u64 GpuPreparedScene3D::cpu_bytes() const {
    u64 bytes = sizeof(*this) + records.capacity() * sizeof(GpuInstance3D) + spheres.capacity() * sizeof(Vec4f) +
                scales.capacity() * sizeof(f32) +
                (uploaded_rows.capacity() + uploaded_local_rows.capacity()) * sizeof(u32) +
                batches.capacity() * sizeof(Batch);
    for (const auto& source : sources)
        bytes += source.first.capacity() * sizeof(u32);
    return bytes;
}
std::shared_ptr<IPreparedSceneBackend3D> GpuRenderer3D::prepare(const Scene3D& scene, const PrepareOptions3D& options,
                                                                RenderDebugStats3D& stats) {
    if (!validate_material_inputs(scene))
        return {};
    const std::array sources{&scene, scene.overlay_if_any()};
    u64 count = 0, draws = 0, joints = 0;
    for (const auto* source : sources)
        if (source) {
            constexpr u64 max_joints = std::numeric_limits<u32>::max() / sizeof(Mat4f);
            if (source->joint_matrices().size() > max_joints - joints)
                return {};
            joints += source->joint_matrices().size();
            draws += source->draws().size();
            for (const auto& draw : source->draws()) {
                const auto* mesh = dynamic_cast<const GpuMesh3D*>(draw.mesh.backend().get());
                if (!mesh || !mesh->device || *mesh->device != _device->handle() ||
                    (draw.skinned && !_skinning_available))
                    return {};
                for (const auto* value :
                     {&draw.material.texture, &draw.material.metallic_roughness, &draw.material.normal,
                      &draw.material.occlusion, &draw.material.emissive_texture}) {
                    if (!*value)
                        continue;
                    const auto* texture = dynamic_cast<const GpuTextureBackend*>(value->backend().get());
                    if (!texture || !texture->texture() || !texture->texture().belongs_to(_device->handle()) ||
                        value->array_layers())
                        return {};
                }
                if (draw.material.graph_maps) { // (an array: Renderer3D::create_map_array's)
                    const auto* maps = dynamic_cast<const GpuTextureBackend*>(draw.material.graph_maps.backend().get());
                    if (!maps || !maps->texture() || !maps->texture().belongs_to(_device->handle()) ||
                        !draw.material.graph_maps.array_layers())
                        return {};
                }
                count += draw.count;
            }
        }
    constexpr u64 row_bytes = sizeof(GpuInstance3D) + sizeof(Vec4f) + sizeof(f32) + 3 * sizeof(u32);
    if (count > std::numeric_limits<u32>::max() / sizeof(GpuInstance3D) || draws > std::numeric_limits<u32>::max() ||
        sizeof(GpuPreparedScene3D) + count * row_bytes + draws * (sizeof(u32) + sizeof(GpuPreparedScene3D::Batch)) >
            options.max_cpu_bytes)
        return {};
    auto prepared = std::make_shared<GpuPreparedScene3D>();
    prepared->owner = this;
    prepared->device = _device->shared();
    prepared->frame = _owner->_frame_serial;
    prepared->records.resize(count);
    prepared->spheres.resize(count);
    prepared->scales.resize(count);
    prepared->batches.reserve(draws);
    u32 first = 0;
    for (u32 s = 0; s < 2; ++s) {
        if (!sources[s])
            continue;
        const auto& source = *sources[s];
        auto& captured = prepared->sources[s];
        captured.scene = &source;
        captured.lifetime = source.draw_lifetime();
        captured.identity = source.draw_identity();
        captured.revision = source.draw_revision();
        captured.pose = source.pose_revision();
        captured.first.reserve(source.draws().size());
        for (const auto& draw : source.draws()) {
            captured.first.push_back(first);
            if (draw.batch)
                prepared->batches.push_back({&draw.batch, draw.batch.revision()});
            const auto* mesh = static_cast<const GpuMesh3D*>(draw.mesh.backend().get());
            const auto instances =
                draw.batch ? draw.batch.instances() : source.instances().subspan(draw.first, draw.count);
            const auto bounds = draw.mesh.bounds();
            const auto base = draw.material.base_color_linear();
            const auto fill = [&](u32 begin, u32 end) {
                for (u32 i = begin; i < end; ++i) {
                    const auto& instance = instances[i];
                    Vec3f centre = bounds.center(), world{};
                    f32 radius = bounds.radius(), world_radius = 0;
                    if (draw.skinned)
                        skin_sphere(mesh->skin_bounds,
                                    source.joint_matrices().subspan(source.skin_offsets()[draw.skin_first + i],
                                                                    mesh->skin_bounds.size()),
                                    centre, radius);
                    prepared->scales[first + i] = sphere_of(instance.transform, centre, radius, world, world_radius);
                    prepared->spheres[first + i] = {world.x, world.y, world.z, world_radius};
                    prepared->records[first + i] = pack_instance(instance, base, draw.clip);
                }
            };
            constexpr u32 chunk = 1024;
            if (_owner->_jobs && draw.count >= 2048) {
                _owner->_jobs->parallel_for(static_cast<i32>((draw.count + chunk - 1) / chunk), [&](i32 part) {
                    const u32 begin = static_cast<u32>(part) * chunk;
                    fill(begin, std::min(begin + chunk, draw.count));
                });
            } else
                fill(0, draw.count);
            first += draw.count;
            stats.preparation_skin_bounds += draw.skinned ? draw.count : 0;
        }
    }
    stats.preparation_records = count;
    stats.preparation_cpu_bytes = prepared->cpu_bytes();
    return prepared;
}
bool GpuRenderer3D::render_prepared(IViewBackend3D& view, IPreparedSceneBackend3D& input, RenderDebugStats3D& stats) {
    auto* prepared = dynamic_cast<GpuPreparedScene3D*>(&input);
    return prepared && prepared->owner == this && prepared->valid() &&
           render_scene(view, *prepared->sources[0].scene, stats, prepared);
}
bool GpuRenderer3D::render_geometry_prepared(const GeometryTargets3D& targets, IPreparedSceneBackend3D& input,
                                             RenderDebugStats3D& stats) {
    auto* prepared = dynamic_cast<GpuPreparedScene3D*>(&input);
    return prepared && prepared->owner == this && prepared->valid() &&
           render_geometry_scene(targets, *prepared->sources[0].scene, stats, prepared);
}

void GpuRenderer3D::upload_joints(FrameCtx& ctx) {
    const u32 joint_bytes = ctx.joint_total * static_cast<u32>(sizeof(Mat4f));
    const u32 mask = (ctx.scenes[0] ? 1u : 0u) | (ctx.scenes[1] ? 2u : 0u);
    if (ctx.prepared && ctx.prepared->joints_generation && ctx.prepared->joints_generation == _joints_generation &&
        ctx.prepared->joint_mask == mask && _joints && _joints->size() >= joint_bytes) {
        ctx.joints_uploaded = true;
        ++ctx.stats.shared_joint_uploads;
        ctx.stats.shared_joint_bytes += joint_bytes;
        return;
    }
    ensure_buffer(_joints, joint_bytes, min_joint_buffer);
    const std::function<void(std::span<u8>)> fill_joints = [&](std::span<u8> out) {
        for (u32 s = 0; s < 2; ++s) {
            if (ctx.scenes[s] && !ctx.scenes[s]->joint_matrices().empty()) {
                std::memcpy(out.data() + static_cast<std::size_t>(ctx.joint_base[s]) * sizeof(Mat4f),
                            ctx.scenes[s]->joint_matrices().data(),
                            ctx.scenes[s]->joint_matrices().size() * sizeof(Mat4f));
            }
        }
    };
    _device->upload_storage_buffer(_joints->handle(), 0, joint_bytes, nullptr, /*cycle=*/true, &fill_joints);
    ++_joints_generation;
    if (ctx.prepared) {
        ctx.prepared->joints_generation = _joints_generation;
        ctx.prepared->joint_mask = mask;
    }
    ctx.stats.joint_upload_bytes += joint_bytes;
    ctx.joints_uploaded = true;
}

GpuInstance3D GpuRenderer3D::pack_instance(const MeshInstance3D& instance, LinearColor m, DrawClip3D clip) const {
    GpuInstance3D g;
    std::memcpy(g.model, instance.transform.m, sizeof(g.model));
    const Mat4f& t = instance.transform;
    const Vec3f c0{t.m[0], t.m[1], t.m[2]}, c1{t.m[4], t.m[5], t.m[6]}, c2{t.m[8], t.m[9], t.m[10]};
    // Cofactors: the inverse transpose times the determinant, its sign kept. A mirror turns the triangles over too, so
    // that its outer faces are the back ones: the normal turned in here is turned out again by the fragment shaders'
    // gl_FrontFacing.
    const Vec3f n0 = cross(c1, c2), n1 = cross(c2, c0), n2 = cross(c0, c1);
    // (the second column's w: how the clip plane meets the copy, kin_clip_distance)
    f32 normal[12] = {n0.x, n0.y, n0.z, 0.0f, n1.x, n1.y, n1.z, f32(clip), n2.x, n2.y, n2.z, 0.0f};
    const u32 id = instance.id + 1; // 0: nothing there
    std::memcpy(&normal[3], &id, sizeof(id));
    // (the third column's w: the copy's lightmap placement plus one, as bits: mesh_lightmap.vert)
    std::memcpy(&normal[11], &instance.lightmap, sizeof(instance.lightmap));
    std::memcpy(g.normal, normal, sizeof(g.normal));
    const Color tint = instance.tint;
    g.color[0] = m.r * _srgb_to_linear[tint.r];
    g.color[1] = m.g * _srgb_to_linear[tint.g];
    g.color[2] = m.b * _srgb_to_linear[tint.b];
    g.color[3] = m.a * static_cast<f32>(tint.a) / 255.0f;
    return g;
}

// The retained instance tables' whole budget (make_room): a batch over it can never be retained, so it is never
// "wanted".
constexpr u64 retained_budget = 32 * 1024 * 1024;

void GpuRenderer3D::retain_instances(DrawRef& ref, FrameCtx& ctx) {
    const u32 previous = std::exchange(ref.retained, ~0u);
    const auto& draw = *ref.draw;
    if (!_retained_enabled || !draw.batch || (ctx.taa && !taa_retainable(ref)) || ctx.scene.lod.occlusion.enabled ||
        ref.skinned || ref.clustered || ref.levels != 1 || draw.material.shader.backend() ||
        (draw.material.blend != Blend3D::Opaque && draw.material.blend != Blend3D::Mask))
        return;
    const auto& batch = draw.batch;
    const u64 id = batch.identity(), frame = _retained_frames;
    const LinearColor color = draw.material.base_color_linear();
    // The batch's table in this colour; else one of its tables in another colour unused for a whole GPU frame (an
    // animated colour uploads once a frame into the same table or two, as one table did, rather than leaving a table
    // behind for every colour); else a new one.
    u32 slot = ~0u, idle = ~0u;
    if (previous < _retained.size()) {
        const RetainedTable& t = _retained[previous];
        if (t.buffer && !t.direct && t.id == id && t.color == color)
            slot = previous;
    }
    // Collection can compact slots, and earlier draws may evict this table.
    // Only an exact live match bypasses the original lookup/replacement order.
    for (u32 i = 0; slot == ~0u && i < _retained.size(); ++i) {
        const RetainedTable& t = _retained[i];
        if (!t.buffer || t.direct || t.id != id)
            continue;
        if (t.color == color) {
            slot = i;
            break;
        }
        if (t.frame + 1 < frame && (idle == ~0u || t.used < _retained[idle].used))
            idle = i;
    }
    if (slot == ~0u)
        slot = idle;
    if (slot == ~0u) {
        const u64 bytes = batch.instances().size_bytes() / sizeof(MeshInstance3D) * sizeof(GpuInstance3D);
        if (!make_room(id, bytes, false, ctx.stats)) {
            ++ctx.stats.retained_refused;
            if (bytes <= retained_budget && bytes > _retained_wanted.bytes)
                _retained_wanted = {id, bytes, batch.lifetime()};
            return;
        }
        auto buffer = std::make_shared<GpuBuffer>(
            _device->create_buffer(SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, nullptr, static_cast<u32>(bytes)));
        slot = 0;
        while (slot < _retained.size() && _retained[slot].buffer)
            ++slot;
        if (slot == _retained.size())
            _retained.emplace_back();
        RetainedTable& fresh = _retained[slot];
        fresh.id = id;
        fresh.lifetime = batch.lifetime();
        fresh.buffer = std::move(buffer);
        _retained_bytes += static_cast<u32>(bytes);
        if (_retained_reserved.id == id && !_retained_reserved.direct)
            _retained_reserved = {};
    }
    auto& table = _retained[slot];
    const u64 serial = _owner->_frame_serial;
    // Earlier views in the same GPU frame must keep their backing allocation, so at most one upload per table/frame.
    const bool dirty = table.revision != batch.revision() || table.color != color;
    if (dirty && (table.claimed == _retained_epoch || table.upload_frame == serial))
        return;
    if (dirty) {
        // An edit to a table holding this batch in this colour (same layout) sends only the copies edited since,
        // written in place. Not when a draw of this GPU frame reads the table already: the frame's uploads land before
        // all its draws, so an earlier view would see the edit (the whole table, cycled, leaves its draws the old
        // storage); nor when over half changed (the whole table then, cycled, waits for no read of the last frame).
        u32 changed = draw.count;
        if (table.color == color && table.revision != 0 && table.layout == batch.layout_revision() &&
            table.serial != serial) {
            _retained_ranges.clear();
            batch.changed_ranges_since(table.revision, _retained_ranges);
            changed = 0;
            for (const auto& range : _retained_ranges)
                changed += range.count;
        }
        constexpr u32 chunk = 2048;
        const bool partial = 2 * static_cast<u64>(changed) <= draw.count;
        const std::function<void(std::span<u8>)> fill = [&](std::span<u8> out) {
            // Cycling needs a complete table, including the unchanged records; a partial write holds the changed ones,
            // range after range. Pack independent slices directly into staging, without a CPU mirror.
            const auto pack = [&](u32 first, u32 end) {
                if (!partial) {
                    for (u32 i = first; i < end; ++i) {
                        const auto record =
                            ref.prepared_records ? ref.prepared_records[i] : pack_instance(ref.instances[i], color);
                        std::memcpy(out.data() + static_cast<std::size_t>(i) * sizeof(record), &record, sizeof(record));
                    }
                    return;
                }
                auto r =
                    static_cast<std::size_t>(std::upper_bound(_retained_starts.begin(), _retained_starts.end(), first) -
                                             _retained_starts.begin()) -
                    1;
                for (u32 k = first; k < end; ++k) {
                    while (r + 1 < _retained_starts.size() && _retained_starts[r + 1] <= k)
                        ++r;
                    const auto record =
                        ref.prepared_records
                            ? ref.prepared_records[_retained_ranges[r].first + (k - _retained_starts[r])]
                            : pack_instance(ref.instances[_retained_ranges[r].first + (k - _retained_starts[r])],
                                            color);
                    std::memcpy(out.data() + static_cast<std::size_t>(k) * sizeof(record), &record, sizeof(record));
                }
            };
            const u32 records = partial ? changed : draw.count;
            if (_owner->_jobs && records >= 4 * chunk)
                _owner->_jobs->parallel_for(static_cast<i32>((records + chunk - 1) / chunk), [&](i32 task) {
                    const u32 first = static_cast<u32>(task) * chunk;
                    pack(first, std::min(first + chunk, records));
                });
            else
                pack(0, records);
        };
        if (partial) {
            _retained_spans.clear();
            _retained_starts.clear();
            u32 at = 0;
            for (const auto& range : _retained_ranges) {
                constexpr u32 record = sizeof(GpuInstance3D);
                _retained_spans.push_back({range.first * record, range.count * record});
                _retained_starts.push_back(at);
                at += range.count;
            }
            _device->upload_storage_ranges(table.buffer->handle(), _retained_spans, fill);
            ctx.stats.retained_upload_bytes += static_cast<u64>(changed) * sizeof(GpuInstance3D);
        } else {
            _device->upload_storage_buffer(table.buffer->handle(), 0, table.buffer->size(), nullptr, true, &fill);
            ctx.stats.retained_upload_bytes += table.buffer->size();
        }
        table.revision = batch.revision();
        table.color = color;
        table.layout = batch.layout_revision();
        table.upload_frame = serial;
    }
    table.claimed = _retained_epoch;
    table.frame = frame;
    table.serial = serial;
    table.used = ++_retained_claims;
    ref.retained = slot;
    ctx.stats.retained_instances += draw.count;
}

bool GpuRenderer3D::taa_retainable(const DrawRef& ref) const {
    if (!_taa_retained_available || ref.mesh->dynamic)
        return false; // (a morphing mesh's velocity is its vertices' too: the streamed pre-pass variant's)
    const GpuSurfaceShader3D* surface = pass_surface(ref.draw->material);
    return !(surface && surface->offsets());
}

bool GpuRenderer3D::scene_retention_eligible(const DrawRef& ref) {
    const auto& draw = *ref.draw;
    return !ref.batch && !ref.skinned && !ref.clustered && ref.levels == 1 && !draw.material.shader.backend() &&
           !draw.material.wireframe && !draw.material_live() &&
           (draw.material.blend == Blend3D::Opaque || draw.material.blend == Blend3D::Mask);
}

void GpuRenderer3D::retain_scene_instances(FrameCtx& ctx) {
    // Share storage, not draw order: material changes and equal-depth surfaces
    // must keep exactly the same order as the streamed path.
    const auto unbind = [&](u32 s) {
        if (_direct_bound_slots[s] == ~0u)
            return;
        for (const u32 r : _direct_ref_updates[s]) {
            auto& ref = _refs[r];
            ref.retained = ~0u;
            ref.retained_first = 0;
            ref.direct = false;
            ref.cached_spheres = nullptr;
        }
        _direct_bound_slots[s] = ~0u;
        _direct_bound_spheres[s] = nullptr;
    };
    if (!_retained_enabled || ctx.prepared || (ctx.taa && !_taa_retained_available) ||
        ctx.scene.lod.occlusion.enabled || !ctx.scene.debug.retain_scene_instances) {
        for (u32 s = 0; s < ctx.scenes.size(); ++s)
            unbind(s);
        return;
    }
    for (u32 s = 0; s < ctx.scenes.size(); ++s) {
        const auto retain_source = [&]() -> bool {
            const auto* source = ctx.scenes[s];
            if (!source || source->instances_exposed() || source->lod.enabled || !source->debug.retain_scene_instances)
                return false;
            const auto visit = [&](auto&& consume) {
                if (_ref_update_valid) {
                    for (const u32 r : _direct_ref_updates[s])
                        consume(_refs[r]);
                } else {
                    for (auto& ref : _refs)
                        if (ref.scene == s && ref.retainable)
                            consume(ref);
                }
            };
            const u64 id = source->draw_identity();
            const u64 revision = source->draw_layout_revision();
            // Seen before at this revision (by a render of a few scenes ago: several may share a frame).
            std::array<u64, 2> previous{};
            {
                auto known = std::ranges::find_if(_direct_seen, [&](const auto& e) { return e[0] == id; });
                if (known == _direct_seen.end())
                    known = _direct_seen.begin() + (_direct_seen_next++ % _direct_seen.size());
                previous = std::exchange(*known, std::array{id, revision});
            }
            const u64 bytes = source->instances().size() * sizeof(GpuInstance3D);
            u32 slot = ~0u;
            for (u32 i = 0; i < _retained.size(); ++i)
                if (_retained[i].buffer && _retained[i].direct && _retained[i].id == id) {
                    slot = i;
                    break;
                }
            if (slot == ~0u && previous != std::array{id, revision})
                return false;
            const bool current = slot != ~0u && _retained[slot].revision == revision &&
                                 _retained[slot].buffer->size() == bytes && !_retained[slot].bounds.empty();
            u32 copies = current ? _retained[slot].direct_instances : 0;
            if (!current) {
                u32 draws = 0;
                visit([&](const DrawRef& ref) {
                    ++draws;
                    copies += ref.draw->count;
                });
                // One/few draws already have a compact streaming path. Stable scene
                // revisions reuse this admission count as well as their records.
                if (draws < 32 || copies < 256)
                    return false;
            }
            const u64 serial = _owner->_frame_serial;
            if (slot != ~0u) {
                const auto& table = _retained[slot];
                const bool dirty = table.revision != revision || table.buffer->size() != bytes || table.bounds.empty();
                // As with explicit batches, never overwrite an upload already used
                // in this GPU frame. Later consumers stream their current records.
                if (dirty && (table.claimed == _retained_epoch || table.upload_frame == serial))
                    return false;
                if (table.buffer->size() != bytes) {
                    drop_table(_retained[slot]);
                    slot = ~0u;
                }
            }
            if (slot == ~0u) {
                if (!make_room(id, bytes, false, ctx.stats, true)) {
                    ++ctx.stats.retained_refused;
                    if (bytes <= retained_budget && bytes > _retained_wanted.bytes)
                        _retained_wanted = {id, bytes, source->draw_lifetime(), true};
                    return false;
                }
                auto buffer = std::make_shared<GpuBuffer>(_device->create_buffer(
                    SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, nullptr, static_cast<u32>(bytes)));
                slot = 0;
                while (slot < _retained.size() && _retained[slot].buffer)
                    ++slot;
                if (slot == _retained.size())
                    _retained.emplace_back();
                auto& table = _retained[slot];
                table.id = id;
                table.direct = true;
                table.scene_lifetime = source->draw_lifetime();
                table.lifetime = table.scene_lifetime;
                table.buffer = std::move(buffer);
                _retained_bytes += static_cast<u32>(bytes);
                if (_retained_reserved.id == id && _retained_reserved.direct)
                    _retained_reserved = {};
            }
            auto& table = _retained[slot];
            // A moved scene can contain commands at revision zero. Empty bounds
            // distinguish a fresh table from a valid table holding that revision.
            if (table.revision != revision || table.bounds.empty()) {
                const std::function<void(std::span<u8>)> fill = [&](std::span<u8> out) {
                    // Unused (skinned/transparent/custom) rows are never indexed.
                    std::memset(out.data(), 0, out.size());
                    visit([&](const DrawRef& ref) {
                        const auto base = ref.draw->material.base_color_linear();
                        for (u32 i = 0; i < ref.draw->count; ++i) {
                            const auto record = pack_instance(ref.instances[i], base, ref.draw->clip);
                            std::memcpy(out.data() + std::size_t(ref.draw->first + i) * sizeof(record), &record,
                                        sizeof(record));
                        }
                    });
                };
                _device->upload_storage_buffer(table.buffer->handle(), 0, table.buffer->size(), nullptr, true, &fill);
                table.revision = revision;
                table.upload_frame = serial;
                ctx.stats.retained_upload_bytes += bytes;
                ctx.stats.direct_upload_bytes += bytes;
            } else {
                ++ctx.stats.direct_cache_hits;
            }
            if (table.bounds_revision != revision || table.bounds.empty()) {
                const u64 old_bytes = table.bounds.capacity() * sizeof(Vec4f);
                if (table.bounds.size() != source->instances().size())
                    std::vector<Vec4f>(source->instances().size()).swap(table.bounds);
                _bounds_cache_bytes -= static_cast<u32>(old_bytes);
                _bounds_cache_bytes += static_cast<u32>(table.bounds.capacity() * sizeof(Vec4f));
                _bounds_cache_grew = true;
                visit([&](const DrawRef& ref) {
                    for (u32 i = 0; i < ref.draw->count; ++i) {
                        Vec3f centre;
                        f32 radius;
                        sphere_of(ref.instances[i].transform, ref.center, ref.radius, centre, radius);
                        table.bounds[ref.draw->first + i] = {centre.x, centre.y, centre.z, radius};
                    }
                });
                table.bounds_revision = revision;
                ctx.stats.bounds_cache_rebuilt += copies;
                ctx.stats.bounds_instance_tests += copies;
                ctx.stats.direct_bounds_rebuilt += copies;
            }
            table.claimed = _retained_epoch;
            table.frame = _retained_frames;
            table.serial = serial;
            table.used = ++_retained_claims;
            table.direct_instances = copies;
            // Validate the current table after explicit batches have had their
            // normal opportunity to evict it. Only unchanged bindings skip writes.
            // (Under TAA only the draws whose passes have indexed velocity variants read the table; the others stream.)
            if (!_ref_update_valid || _direct_bound_slots[s] != slot ||
                _direct_bound_spheres[s] != table.bounds.data() || _direct_bound_taa[s] != ctx.taa)
                visit([&](DrawRef& ref) {
                    const bool bound = !ctx.taa || taa_retainable(ref);
                    ref.retained = bound ? slot : ~0u;
                    ref.retained_first = bound ? ref.draw->first : 0;
                    ref.direct = bound;
                    ref.cached_spheres = bound ? table.bounds.data() + ref.draw->first : nullptr;
                });
            if (_ref_update_valid) {
                _direct_bound_slots[s] = slot;
                _direct_bound_spheres[s] = table.bounds.data();
                _direct_bound_taa[s] = ctx.taa;
            }
            ctx.stats.retained_instances += copies;
            ctx.stats.direct_retained_instances += copies;
            ctx.stats.bounds_cache_instances += copies;
            return true;
        };
        if (!retain_source())
            unbind(s);
    }
}

void GpuRenderer3D::drop_table(RetainedTable& table) {
    // No wait for the GPU: SDL_ReleaseGPUBuffer defers the destruction until the submitted work that uses the buffer is
    // done.
    if (table.buffer)
        _retained_bytes -= table.buffer->size();
    _bounds_cache_bytes -= static_cast<u32>(table.bounds.capacity() * sizeof(Vec4f));
    _retained_previous_bytes -= table.previous ? table.previous->size() : 0;
    table = {};
}

bool GpuRenderer3D::make_room(u64 id, u64 bytes, bool active_too, RenderDebugStats3D& stats, bool direct) {
    // Room for a new table of `bytes` within the 32 MiB / 128 tables, less what the collection kept for another batch.
    // It evicts, least recently claimed first, tables not claimed for a whole GPU frame; with `active_too` (the
    // collection, for the last frame's largest refused batch) tables claimed last frame too, while all of those it
    // evicts are smaller than the batch, so that retention settles on the larger batches instead of trading places
    // every frame. Never a table claimed this frame: this frame's draws hold its slot (and maybe its spheres).
    constexpr u64 budget = retained_budget;
    constexpr u32 max_tables = 128;
    if (bytes > budget)
        return false;
    const u64 frame = _retained_frames;
    const bool others = _retained_reserved.id && (_retained_reserved.id != id || _retained_reserved.direct != direct);
    const u64 held = others ? _retained_reserved.bytes : 0;
    u32 live = others ? 1u : 0u;
    for (const RetainedTable& t : _retained)
        live += t.buffer ? 1u : 0u;
    const auto fits = [&](u64 freed, u32 count) {
        return live - count < max_tables && _retained_bytes - freed + held + bytes <= budget;
    };
    if (fits(0, 0))
        return true;
    _retained_victims.clear();
    for (u32 i = 0; i < _retained.size(); ++i) {
        const RetainedTable& t = _retained[i];
        if (t.buffer && t.frame != frame && (active_too || t.frame + 1 < frame))
            _retained_victims.push_back(i);
    }
    std::sort(_retained_victims.begin(), _retained_victims.end(),
              [&](u32 a, u32 b) { return _retained[a].used < _retained[b].used; });
    u64 freed = 0, active = 0;
    u32 count = 0;
    for (const u32 v : _retained_victims) {
        if (fits(freed, count))
            break;
        const RetainedTable& t = _retained[v];
        if (t.frame + 1 >= frame && (active += t.buffer->size()) >= bytes)
            break; // later ones are all claimed last frame too
        freed += t.buffer->size();
        ++count;
    }
    if (!fits(freed, count))
        return false;
    for (u32 k = 0; k < count; ++k)
        drop_table(_retained[_retained_victims[k]]);
    stats.retained_evictions += count;
    return true;
}

void GpuRenderer3D::cache_instance_bounds(DrawRef& ref, RenderDebugStats3D& stats) {
    // LOD needs sphere_of's original scale too: dividing its rounded radius back
    // out can change a threshold. Posed bounds likewise stay on the existing path.
    if (ref.skinned || ref.levels != 1)
        return;
    // A batch's spheres are kept once, in whichever of its tables (they differ in colour only) has them. They move to
    // the table this draw uses; one it does not use is marked claimed this frame, so that no eviction frees them under
    // this render.
    const u64 id = ref.draw->batch.identity();
    u32 holder = ~0u;
    // A successful claim was validated immediately before this call. Bounds
    // already on its table need no second search through the retained pool.
    if (ref.retained != ~0u && !_retained[ref.retained].bounds.empty())
        holder = ref.retained;
    if (holder == ~0u)
        for (u32 i = 0; i < _retained.size(); ++i) {
            const RetainedTable& t = _retained[i];
            if (!t.buffer || t.direct || t.id != id || (holder != ~0u && t.bounds.empty()))
                continue;
            holder = i;
            if (!t.bounds.empty())
                break;
        }
    if (holder == ~0u)
        return;
    const u32 slot = ref.retained != ~0u ? ref.retained : holder;
    if (slot != holder && !_retained[holder].bounds.empty()) {
        std::swap(_retained[slot].bounds, _retained[holder].bounds);
        std::swap(_retained[slot].bounds_revision, _retained[holder].bounds_revision);
    }
    auto& table = _retained[slot];
    table.frame = _retained_frames;
    if (table.bounds.empty()) {
        // Fixed-size batches: one exact-size allocation per table, never a growing
        // per-copy mirror alongside the old scratch. GPU tables cap this at 4 MiB.
        table.bounds = std::vector<Vec4f>(ref.draw->count);
        _bounds_cache_bytes += static_cast<u32>(table.bounds.capacity() * sizeof(Vec4f));
        _bounds_cache_grew = true;
    }
    if (table.bounds_revision != ref.draw->batch.revision()) {
        // Only the copies edited (a few scattered over a big batch: not the span from the first to the last).
        _bounds_ranges.clear();
        ref.draw->batch.changed_ranges_since(table.bounds_revision, _bounds_ranges);
        for (const auto& changed : _bounds_ranges) {
            for (u32 i = changed.first; i < changed.first + changed.count; ++i) {
                Vec3f centre;
                f32 radius;
                sphere_of(ref.instances[i].transform, ref.center, ref.radius, centre, radius);
                table.bounds[i] = {centre.x, centre.y, centre.z, radius};
            }
            stats.bounds_cache_rebuilt += changed.count;
            stats.bounds_instance_tests += changed.count;
        }
        table.bounds_revision = ref.draw->batch.revision();
    }
    // Updating CPU bounds is independent of the GPU record version/material colour.
    // A later view that must stream GPU records can still use these current bounds.
    ref.cached_spheres = table.bounds.data();
    stats.bounds_cache_instances += ref.draw->count;
}

// Baked probes once a copy (probe_copies.comp): each owed table's and the streamed copies' light from their spheres,
// before the passes that read it.
void GpuRenderer3D::probe_copies_pass(FrameCtx& ctx) {
    if (!ctx.probe_copies || _probe_jobs.empty() || !ctx.commands)
        return;
    const SDL_GPUTextureSamplerBinding probes{ctx.baked->probes.handle(), _point_sampler};
    struct Params {
        f32 lo[4], size[4];
        u32 count[4], at[4];
    } u{};
    const Vec3f lo = ctx.baked->probe_area.min, size = ctx.baked->probe_area.size();
    put(u.lo, lo, ctx.probe_limit);
    put(u.size, size, 0.0f);
    u.count[0] = ctx.baked->probes.width();
    u.count[1] = ctx.baked->probes.height();
    u.count[2] = ctx.baked->probe_depth;
    for (const ProbeCopyJob& job : _probe_jobs) {
        const SDL_GPUStorageBufferReadWriteBinding out{.buffer = job.out, .cycle = true};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(ctx.commands, nullptr, 0, &out, 1);
        if (!pass)
            continue;
        SDL_BindGPUComputePipeline(pass, _probe_copy_pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, &probes, 1);
        SDL_GPUBuffer* spheres =
            job.table == ~0u ? _probe_sphere_buffer->handle() : _probe_table_sphere_buffer->handle();
        SDL_BindGPUComputeStorageBuffers(pass, 0, &spheres, 1);
        u.count[3] = job.rows;
        u.at[0] = job.first;
        SDL_PushGPUComputeUniformData(ctx.commands, 0, &u, sizeof(u));
        SDL_DispatchGPUCompute(pass, (job.rows + 63) / 64, 1, 1);
        SDL_EndGPUComputePass(pass);
        ++ctx.stats.probe_copy_dispatches;
        ctx.stats.probe_copy_rows += job.rows;
        if (job.table != ~0u) {
            RetainedTable& table = _retained[job.table];
            table.probes_revision = table.revision;
            table.probes_bake = ctx.baked;
            table.probes_limit = ctx.probe_limit;
        }
    }
    _probe_jobs.clear();
}

// The buffer a copy's probe light is in for the stock baked variants (KinProbeCopies): its table's, the streamed
// copies', or none (each pixel takes the probes).
SDL_GPUBuffer* GpuRenderer3D::probe_copies_for(const FrameCtx& ctx, const DrawRef& ref) const {
    if (ctx.probe_copies) {
        if (ref.retained != ~0u) {
            const RetainedTable& table = _retained[ref.retained];
            if (table.probes && table.probes_revision == table.revision && table.probes_bake == ctx.baked &&
                table.probes_limit == ctx.probe_limit)
                return table.probes->handle();
        } else if (_probe_copies_streamed && _probe_copy_buffer) {
            return _probe_copy_buffer->handle();
        }
    }
    return _probe_copy_dummy ? _probe_copy_dummy->handle() : nullptr;
}

void GpuRenderer3D::swap_layout(ParkedLayout& p) {
    // (Swapped, not copied: the refs' pointers into their result words move with them.)
    std::swap(p.keys, _prepared_keys);
    std::swap(p.valid, _prepared_valid);
    std::swap(p.total, _prepared_total);
    std::swap(p.piece_cascades, _piece_cascades);
    std::swap(p.refs, _refs);
    std::swap(p.ref_results, _ref_results);
    std::swap(p.piece_results, _piece_results);
    std::swap(p.tasks, _tasks);
    std::swap(p.pieces, _pieces);
    std::swap(p.draws, _prepared_draws);
    std::swap(p.groups, _prepared_groups);
    std::swap(p.batches, _prepared_batches);
    std::swap(p.update_keys, _ref_update_keys);
    std::swap(p.live_updates, _live_ref_updates);
    std::swap(p.direct_updates, _direct_ref_updates);
    std::swap(p.update_cull, _ref_update_cull);
    std::swap(p.update_valid, _ref_update_valid);
    std::swap(p.update_shadows, _ref_update_shadows);
    std::swap(p.bound_slots, _direct_bound_slots);
    std::swap(p.bound_spheres, _direct_bound_spheres);
    std::swap(p.local_static, _local_static_refs);
    std::swap(p.local_static_valid, _local_static_refs_valid);
    std::swap(p.refs_serial, _refs_serial);
}

void GpuRenderer3D::cull_and_upload(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    RenderDebugStats3D& stats = ctx.stats;
    const Lights3D& lights = scene.lights;
    const Bounds3D& area = lights.shadow_area;
    // The draws of both scenes, each with its instances where the scene keeps them.
    std::array<PreparedKey, 2> keys{};
    bool eligible = true;
    for (u32 s = 0; s < 2; ++s)
        if (const Scene3D* submitted = ctx.scenes[s]) {
            keys[s] = {submitted,
                       submitted->draws().data(),
                       submitted->instances().data(),
                       submitted->draws().size(),
                       submitted->draw_identity(),
                       submitted->draw_layout_revision()};
            eligible = eligible && !submitted->lod.enabled;
        }
    // Another scene's than the layout's (two scenes drawn in turn): the layout kept for it swapped in, this one kept
    // aside in its place (or in that of the one drawn longest ago).
    {
        const auto same_scenes = [&](const std::array<PreparedKey, 2>& other) {
            return other[0].identity == keys[0].identity && other[1].identity == keys[1].identity;
        };
        if (!same_scenes(_prepared_keys)) {
            auto parked = std::ranges::find_if(_layouts_parked,
                                               [&](const ParkedLayout& p) { return p.valid && same_scenes(p.keys); });
            if (parked == _layouts_parked.end() && _prepared_valid)
                parked = std::ranges::min_element(_layouts_parked, {}, &ParkedLayout::used);
            if (parked != _layouts_parked.end()) {
                swap_layout(*parked);
                parked->used = ++_layout_use;
                // (Up to 4 MiB a layout kept aside, 12 MiB in all; a bigger one is made again when its turn comes.)
                const ParkedLayout& p = *parked;
                const u64 bytes =
                    p.refs.capacity() * sizeof(DrawRef) + p.pieces.capacity() * sizeof(Piece) +
                    (p.ref_results.capacity() + p.piece_results.capacity() + p.tasks.capacity()) * sizeof(u32) +
                    p.draws.capacity() * sizeof(PreparedDraw) + p.groups.capacity() * sizeof(Scene3D::InstanceGroup);
                if (bytes > 4 * 1024 * 1024)
                    *parked = ParkedLayout{.used = parked->used};
            }
        }
    }
    std::size_t draw_count = 0, group_count = 0;
    for (const auto* submitted : ctx.scenes)
        if (submitted) {
            draw_count += submitted->draws().size();
            group_count += submitted->instance_groups().size();
        }
    eligible = eligible && group_count <= 4096 && _refused_draws.empty();
    bool reuse = eligible && _prepared_valid && keys == _prepared_keys;
    const auto same_bounds = [](const Bounds3D& a, const Bounds3D& b) { return a.min == b.min && a.max == b.max; };
    if (eligible && _prepared_valid && !reuse && draw_count == _prepared_draws.size() &&
        group_count == _prepared_groups.size()) {
        // Same scene/storage, newly submitted commands: validate every layout
        // input before consulting cached draw pointers. Content/quality can change.
        reuse = true;
        for (u32 s = 0; s < 2; ++s) {
            auto live = keys[s], old = _prepared_keys[s];
            live.revision = old.revision = 0;
            reuse = reuse && live == old;
        }
        std::size_t d = 0, g = 0;
        for (const auto* submitted : ctx.scenes)
            if (submitted && reuse) {
                for (const auto& draw : submitted->draws()) {
                    const auto& old = _prepared_draws[d++];
                    if (old.mesh.lock() != draw.mesh.backend() || !same_bounds(old.bounds, draw.mesh.bounds()) ||
                        old.batch != draw.batch.identity() || old.first != draw.first || old.count != draw.count ||
                        old.skinned != draw.skinned || old.skin_first != draw.skin_first ||
                        old.group_first != draw.group_first || old.group_count != draw.group_count) {
                        reuse = false;
                        break;
                    }
                }
                for (const auto& group : submitted->instance_groups()) {
                    const auto& old = _prepared_groups[g++];
                    if (old.first != group.first || old.count != group.count ||
                        !same_bounds(old.world_bounds, group.world_bounds)) {
                        reuse = false;
                        break;
                    }
                }
            }
    }
    if (reuse)
        for (const PreparedBatch& batch : _prepared_batches) {
            const auto& live = _refs[batch.ref].draw->batch;
            if (live.layout_revision() != batch.revision) {
                reuse = false;
                break;
            }
        }
    // Refs point at stable storage; the actual camera planes are always live.
    _ref_frustums = ctx.frustums;
    _ref_whole_frustums = ctx.whole_frustums;
    std::array<bool, 2> cull_flags{};
    for (u32 s = 0; s < ctx.scenes.size(); ++s)
        cull_flags[s] = ctx.scenes[s] && ctx.scenes[s]->cull;
    const bool reuse_updates = reuse && _ref_update_valid && !ctx.prepared && keys == _ref_update_keys;
    if (!reuse_updates) {
        // Static local-shadow membership depends on these same commands and ref
        // layout. Batch contents and poses remain live, and are never members.
        _local_static_refs_valid = false;
        _ref_update_valid = false;
        _refs_serial = ++_refs_serials;
        _direct_bound_slots.fill(~0u);
        _direct_bound_spheres.fill(nullptr);
    }
    _prepared_valid = false;
    if (!reuse) {
        _refs.clear();
        _prepared_batches.clear();
    }
    _bounds_cache_grew = false;
    ++_retained_epoch;
    if (_retained_gc_frame != _owner->_frame_serial) {
        // Between GPU frames (no render's draws hold a slot): expired batches' tables go, without waiting for the GPU.
        _retained_gc_frame = _owner->_frame_serial;
        ++_retained_frames;
        for (RetainedTable& t : _retained) {
            const auto life = t.direct ? t.scene_lifetime.lock() : nullptr;
            if (t.buffer && (t.lifetime.expired() || (t.direct && (!life || *life != t.id))))
                drop_table(t);
        }
        std::erase_if(_retained, [](const RetainedTable& t) { return !t.buffer; });
        // The largest batch/scene refused a table last frame may evict smaller ones claimed then; the room is kept for
        // it this frame. At most one such change a frame.
        _retained_reserved = {};
        const RetainedWant want = std::exchange(_retained_wanted, {});
        const auto life = want.lifetime.lock();
        const bool live = life && (!want.direct || *static_cast<const u64*>(life.get()) == want.id);
        const u32 evicted = stats.retained_evictions;
        if (live && make_room(want.id, want.bytes, true, stats, want.direct) && stats.retained_evictions != evicted)
            _retained_reserved = want;
    }
    _cull_groups.clear();
    _gc.active = false;
    std::array<LodView, 2>& lod = ctx.lod;
    for (u32 s = 0; s < 2; ++s) {
        if (ctx.scenes[s] && ctx.scenes[s]->lod.enabled) {
            lod[s] = lod_view_of(ctx.scenes[s]->lod, ctx.scenes[s]->debug, ctx.scenes[s]->camera,
                                 static_cast<f32>(view->upscaled() ? view->size().y : view->extent().y));
        }
    }
    static_assert(max_local_shadow_layers + max_shadow_cascades + 1 <= 64); // CullGroup's masks
    const auto classify_groups = [&](DrawRef& ref) {
        ref.group_first = static_cast<u32>(_cull_groups.size());
        const auto groups =
            ref.batch ? ref.draw->batch.groups()
                      : ctx.scenes[ref.scene]->instance_groups().subspan(ref.draw->group_first, ref.draw->group_count);
        for (const Scene3D::InstanceGroup& group : groups) {
            const auto& bounds = group.world_bounds;
            if (!std::isfinite(bounds.min.x) || !std::isfinite(bounds.min.y) || !std::isfinite(bounds.min.z) ||
                !std::isfinite(bounds.max.x) || !std::isfinite(bounds.max.y) || !std::isfinite(bounds.max.z) ||
                bounds.min.x > bounds.max.x || bounds.min.y > bounds.max.y || bounds.min.z > bounds.max.z)
                continue;
            CullGroup g;
            g.first = group.first;
            g.end = group.first + group.count;
            const Bounds3D& b = group.world_bounds;
            g.camera = ref.frustum ? box_relation(*ref.frustum, b) : 2;
            if (ref.caster) {
                for (u32 k = 0; k < ctx.cascades; ++k) {
                    const u8 state = box_relation(ctx.cascades > 1 ? ctx.cascade_frustums[k] : ctx.light_frustum, b);
                    if (state)
                        g.sun_mask |= static_cast<u8>(1u << k);
                    if (state == 2)
                        g.sun_inside |= static_cast<u8>(1u << k);
                    if (state) {
                        const GpuFrustum& reach = ctx.cascades > 1 ? ctx.slice_frustums[k] : ctx.frustums[ref.scene];
                        g.sun_reach_planes[k] = shadow_reach::pending_planes({reach.planes.data(), reach.count}, b);
                    }
                }
            }
            if (ref.scene == 0 && casts_into_local(ref.draw->material)) {
                for (u32 v = 0; v < _local_views.size(); ++v) {
                    const LocalView& view = _local_views[v];
                    if (!view.wanted || (view.bounded && box_misses_sphere(b, view.centre, view.radius)))
                        continue;
                    u8 planes;
                    planes = shadow_cull::pending_planes({view.frustum.planes.data(), view.frustum.count}, b);
                    if (planes == shadow_cull::outside)
                        continue;
                    g.local_mask |= u64{1} << v;
                    g.local_planes[v] = planes;
                    if (view.moon && ctx.scene.cull) {
                        const GpuFrustum& reach = view.single_map ? ctx.frustums[0] : view.slice;
                        g.moon_reach_planes[view.layer] =
                            shadow_reach::pending_planes({reach.planes.data(), reach.count}, b);
                    }
                    if (view.bounded && shadow_cull::inside_radius(b, view.centre, view.radius))
                        g.local_radius_inside |= u64{1} << v;
                }
            }
            _cull_groups.push_back(g);
        }
        ref.group_count = static_cast<u32>(_cull_groups.size()) - ref.group_first;
    };
    const auto bind_prepared = [&](DrawRef& ref) {
        if (!ctx.prepared)
            return;
        const auto draw = static_cast<std::size_t>(ref.draw - ctx.scenes[ref.scene]->draws().data());
        ref.prepared_first = ctx.prepared->sources[ref.scene].first[draw];
        ref.prepared_records = ctx.prepared->records.data() + ref.prepared_first;
        ref.cached_spheres = ctx.prepared->spheres.data() + ref.prepared_first;
        ref.prepared_scales = ctx.prepared->scales.data() + ref.prepared_first;
        stats.shared_records += ref.draw->count;
        stats.preparation_cpu_bytes = ctx.prepared->cpu_bytes();
    };
    bool any_levels = false, any_clusters = false, any_skinned = false;
    // Reserve the complete finest cut's upper bound before choosing the cluster path, including sun views only for
    // casters. A draw that cannot fit uses its full level-zero mesh in every dependent pass. This conservative policy
    // needs no GPU readback and cannot leave a partial silhouette; a later GPU per-object fallback can admit cuts
    // whose actual size is much smaller.
    u64 cluster_room = std::min<u64>(scene.lod.max_cluster_triangles, 100'000'000);
    const u64 cluster_views = ctx.shadows ? 1 + std::max(ctx.cascades, 1u) : 1;
    // The frame's joint matrices: the scene's, then the overlay's.
    u32 joint_total = 0;
    std::array<u32, 2> joint_base{};
    for (u32 s = 0; s < 2; ++s) {
        if (!ctx.scenes[s]) {
            continue;
        }
        const bool has_groups = !ctx.scenes[s]->instance_groups().empty();
        joint_base[s] = joint_total;
        joint_total += static_cast<u32>(ctx.scenes[s]->joint_matrices().size());
        if (!reuse)
            for (const Scene3D::Draw& draw : ctx.scenes[s]->draws()) {
                const auto* mesh = dynamic_cast<const GpuMesh3D*>(draw.mesh.backend().get());
                if (draw.count == 0 || !mesh) {
                    continue;
                }
                if (!_refused_draws.empty() && std::ranges::find(_refused_draws, &draw) != _refused_draws.end()) {
                    continue; // (validate_material_inputs: its shader or inputs cannot be drawn with)
                }
                if (draw.skinned && (!_skinning_available || !mesh->skin)) {
                    warn_once(_skin_warned, "3D: skinned meshes cannot be drawn on this device (the skinning shaders "
                                            "were not made): not drawn");
                    continue;
                }
                const Bounds3D& b = draw.mesh.bounds();
                const bool caster = ctx.shadows && s == 0 &&
                                    (draw.material.blend == Blend3D::Opaque || draw.material.blend == Blend3D::Mask) &&
                                    draw.material.casts_shadow && !draw.material.wireframe;
                _refs.push_back(
                    {&draw, draw.batch ? draw.batch.instances().data() : ctx.scenes[s]->instances().data() + draw.first,
                     mesh, s, draw.count,
                     !ctx.scenes[s]->cull              ? nullptr
                     : draw.clip == DrawClip3D::camera ? &_ref_frustums[s]
                                                       : &_ref_whole_frustums[s],
                     caster, b.center(), b.radius()});
                _refs.back().batch = bool(draw.batch);
                _refs.back().subsurface = subsurface_material(draw.material);
                if (draw.skinned) {
                    DrawRef& ref = _refs.back();
                    ref.skinned = true;
                    ref.skin_first = ctx.scenes[s]->skin_offsets().data() + draw.skin_first;
                    ref.joints = ctx.scenes[s]->joint_matrices().data();
                    ref.joint_base = joint_base[s];
                    any_skinned = true;
                }
                // Levels of detail: only for a mesh that has them, drawn in an order that does not matter (blended
                // copies are drawn furthest first, which a draw per level would break).
                if (lod[s].on && mesh->levels.size() > 1 &&
                    (draw.material.blend == Blend3D::Opaque || draw.material.blend == Blend3D::Mask)) {
                    _refs.back().levels = static_cast<u32>(std::min<std::size_t>(mesh->levels.size(), max_mesh_levels));
                    any_levels = true;
                }
                // A mesh with clusters is cut instead (its copies stay in the one run, seen first, then the sun's).
                if (lod[s].on && mesh->clusters &&
                    (draw.material.blend == Blend3D::Opaque || draw.material.blend == Blend3D::Mask)) {
                    const u64 per_copy = u64(mesh->clusters->leaf_triangles) * (caster ? cluster_views : 1u);
                    if (per_copy && draw.count <= cluster_room / per_copy) {
                        _refs.back().clustered = true;
                        any_clusters = true;
                        cluster_room -= per_copy * draw.count;
                        stats.cluster_budget_reserved_triangles += per_copy * draw.count;
                    } else {
                        _refs.back().levels = 1;
                        stats.cluster_budget_fallbacks += draw.count;
                    }
                }
                if (!draw.skinned && ((has_groups && draw.group_count) || (draw.batch && !draw.batch.groups().empty())))
                    classify_groups(_refs.back());
                bind_prepared(_refs.back());
                _refs.back().retainable = scene_retention_eligible(_refs.back()); // (its material is in the cache now)
                _refs.back().sun_kind = sun_kind_of(draw, _refs.back().skinned);
                _refs.back().live = draw.material_live();
                if (draw.batch) {
                    if (eligible) {
                        if (_prepared_batches.size() < 128)
                            _prepared_batches.push_back(
                                {static_cast<u32>(_refs.size() - 1), draw.batch.layout_revision()});
                        else
                            eligible = false;
                    }
                    retain_instances(_refs.back(), ctx);
                    if (!ctx.prepared)
                        cache_instance_bounds(_refs.back(), stats);
                }
            }
    }
    const auto refresh_static = [&](DrawRef& ref) {
        ref.frustum = !ctx.scenes[ref.scene]->cull           ? nullptr
                      : ref.draw->clip == DrawClip3D::camera ? &_ref_frustums[ref.scene]
                                                             : &_ref_whole_frustums[ref.scene];
        ref.caster = ctx.shadows && ref.scene == 0 &&
                     (ref.draw->material.blend == Blend3D::Opaque || ref.draw->material.blend == Blend3D::Mask) &&
                     ref.draw->material.casts_shadow && !ref.draw->material.wireframe;
        // A layout kept through new commands keeps its draws, not their materials.
        ref.subsurface = subsurface_material(ref.draw->material);
        ref.retainable = scene_retention_eligible(ref);
        ref.sun_kind = sun_kind_of(*ref.draw, ref.skinned);
        ref.live = ref.draw->material_live();
    };
    const auto refresh_live = [&](DrawRef& ref, bool keep_direct) {
        if (!keep_direct || !ref.direct) {
            if (!ref.batch)
                ref.retained = ~0u; // retain_instances validates and clears its previous slot
            ref.retained_first = 0;
            ref.direct = false;
            ref.cached_spheres = nullptr;
            ref.prepared_records = nullptr;
            ref.prepared_scales = nullptr;
            bind_prepared(ref);
        }
        if (ref.skinned) {
            // Only the command layout is reused. Poses, bounds, shadow membership
            // and current/previous GPU joint tables are refreshed every render.
            ref.skin_first = ctx.scenes[ref.scene]->skin_offsets().data() + ref.draw->skin_first;
            ref.joints = ctx.scenes[ref.scene]->joint_matrices().data();
            ref.joint_base = joint_base[ref.scene];
            any_skinned = true;
        }
        if (ref.group_count)
            classify_groups(ref);
        if (ref.batch) {
            retain_instances(ref, ctx);
            if (!ctx.prepared)
                cache_instance_bounds(ref, stats);
        }
    };
    if (reuse_updates) {
        // Command revisions prove material/clip eligibility, but culling and
        // shadow enablement can change without submitting any new commands.
        if (cull_flags != _ref_update_cull || ctx.shadows != _ref_update_shadows)
            for (DrawRef& ref : _refs)
                refresh_static(ref);
        for (const u32 r : _live_ref_updates)
            refresh_live(_refs[r], true);
    } else {
        if (reuse)
            for (DrawRef& ref : _refs) {
                refresh_static(ref);
                refresh_live(ref, false);
            }
        // Optional indices into the existing layout, never copies of source
        // content. Large/uncacheable layouts keep the original live traversal.
        _ref_update_valid = eligible && !ctx.prepared && _refs.size() <= 65536;
        if (_ref_update_valid) {
            _live_ref_updates.clear();
            for (auto& direct : _direct_ref_updates)
                direct.clear();
            for (u32 r = 0; r < _refs.size(); ++r) {
                const DrawRef& ref = _refs[r];
                if (ref.batch || ref.skinned || ref.group_count)
                    _live_ref_updates.push_back(r);
                if (ref.retainable)
                    _direct_ref_updates[ref.scene].push_back(r);
            }
            _ref_update_keys = keys;
        }
    }
    _ref_update_cull = cull_flags;
    _ref_update_shadows = ctx.shadows;
    retain_scene_instances(ctx);
    stats.retained_gpu_bytes = _retained_bytes;
    stats.bounds_cache_bytes = _bounds_cache_bytes;
    stats.spatial_groups = static_cast<u32>(_cull_groups.size());

    eligible = eligible && _cull_groups.size() <= 4096;
    ctx.joint_total = joint_total;
    ctx.joint_base = joint_base;

    // Pieces of draws, and tasks of about `chunk` instances each (a big draw
    // split, small ones taken together), for the workers when there are many.
    // Small tasks balance over many workers (22,000 copies in chunks of 4096 made six tasks on a 32-thread
    // machine); the scene must be big enough for waking them to pay (measured: a loss at 1,500 copies, a gain from
    // 2,500).
    constexpr u32 chunk = 512, parallel_from = 2048;
    u32 total = reuse ? _prepared_total : 0, in_task = 0;
    if (!reuse) {
        _pieces.clear();
        _tasks.assign(1, 0);
        for (u32 r = 0; r < static_cast<u32>(_refs.size()); ++r) {
            const DrawRef& ref = _refs[r];
            const u32 count = ref.draw->count;
            u32 next_group = ref.group_first, groups_end = ref.group_first + ref.group_count;
            for (u32 begin = 0; begin < count;) {
                while (next_group < groups_end && _cull_groups[next_group].end <= begin)
                    ++next_group;
                u32 group = ~0u, boundary = count;
                if (next_group < groups_end) {
                    const CullGroup& g = _cull_groups[next_group];
                    if (begin >= g.first) {
                        group = next_group;
                        boundary = g.end;
                    } else
                        boundary = g.first;
                }
                const u32 end = std::min(boundary, begin + (chunk - in_task));
                _pieces.push_back({r, begin, end, total + begin, group});
                in_task += end - begin;
                begin = end;
                if (in_task == chunk) {
                    _tasks.push_back(static_cast<u32>(_pieces.size()));
                    in_task = 0;
                }
            }
            total += count;
        }
        if (_tasks.back() != _pieces.size()) {
            _tasks.push_back(static_cast<u32>(_pieces.size()));
        }
    }
    // Keep only active result words. The common camera-only shape is six
    // words per piece rather than maximum LOD/cascade arrays in every record.
    if (!reuse || _piece_cascades != ctx.cascades) {
        std::size_t words = 0;
        for (Piece& piece : _pieces) {
            piece.result = words;
            words += 2 + (4 + 2 * ctx.cascades) * _refs[piece.ref].levels;
        }
        _piece_results.resize(words);
        std::size_t ref_words = 0;
        for (const DrawRef& ref : _refs)
            ref_words += 3 * ref.levels + (ref.levels > 1 ? 3 : 0) + 2 * ctx.cascades * (1 + ref.levels);
        _ref_results.resize(ref_words);
        u32* at = _ref_results.data();
        for (DrawRef& ref : _refs) {
            if (ref.levels > 1)
                at += 3; // aggregate first/seen/extra; single-level outputs already occupy these words
            ref.level_first = at;
            at += ref.levels;
            ref.level_seen = at;
            at += ref.levels;
            ref.level_extra = at;
            at += ref.levels;
            ref.cascade_first = at;
            at += ctx.cascades;
            ref.cascade_count = at;
            at += ctx.cascades;
            ref.cascade_level_first = {at, ref.levels};
            at += ctx.cascades * ref.levels;
            ref.cascade_level_count = {at, ref.levels};
            at += ctx.cascades * ref.levels;
        }
        _piece_cascades = ctx.cascades;
    }
    if (!reuse || _prepared_keys != keys) {
        for (Piece& piece : _pieces)
            piece.resident_end = 0;
        const auto resident_piece = [&](const Piece& piece) {
            const DrawRef& ref = _refs[piece.ref];
            return piece.group == ~0u && piece.begin == 0 && ref.draw->count == 1 && ref.retainable;
        };
        for (u32 t = 0; t + 1 < _tasks.size(); ++t)
            for (u32 p = _tasks[t]; p < _tasks[t + 1];) {
                const Piece& first = _pieces[p];
                if (!resident_piece(first)) {
                    ++p;
                    continue;
                }
                const DrawRef& ref = _refs[first.ref];
                u32 end = p + 1;
                for (; end < _tasks[t + 1]; ++end) {
                    const Piece& next = _pieces[end];
                    const DrawRef& other = _refs[next.ref];
                    if (!resident_piece(next) || other.scene != ref.scene || other.draw->clip != ref.draw->clip ||
                        other.draw->material.casts_shadow != ref.draw->material.casts_shadow ||
                        next.flat != first.flat + end - p ||
                        other.draw->first + next.begin != ref.draw->first + first.begin + end - p)
                        break;
                }
                if (end - p >= 4)
                    _pieces[p].resident_end = end;
                p = end;
            }
    }
    const u64 previous_pack_bytes = _pack_pieces.capacity() * sizeof(PackPiece) + _pack_tasks.capacity() * sizeof(u32);
    u64 layout_bytes = _refs.capacity() * sizeof(DrawRef) + _ref_results.capacity() * sizeof(u32) +
                       _pieces.capacity() * sizeof(Piece) + _piece_results.capacity() * sizeof(u32) +
                       _tasks.capacity() * sizeof(u32) + _cull_groups.capacity() * sizeof(CullGroup) +
                       previous_pack_bytes;
    const auto ref_update_bytes = [&]() -> u64 {
        return (_live_ref_updates.capacity() + _direct_ref_updates[0].capacity() + _direct_ref_updates[1].capacity()) *
               sizeof(u32);
    };
    const auto discard_ref_updates = [&]() {
        std::vector<u32>().swap(_live_ref_updates);
        for (auto& direct : _direct_ref_updates)
            std::vector<u32>().swap(direct);
        _ref_update_valid = false;
        _direct_bound_slots.fill(~0u);
        _direct_bound_spheres.fill(nullptr);
    };
    // This optional shortcut must not reduce the original layout's admission.
    if (!eligible || layout_bytes + ref_update_bytes() > 16 * 1024 * 1024)
        discard_ref_updates();
    layout_bytes += ref_update_bytes();
    eligible = eligible && _pieces.size() <= 16384 && layout_bytes <= 16 * 1024 * 1024;
    if (eligible) {
        if (!reuse && draw_count <= 8192) {
            _prepared_draws.clear();
            _prepared_groups.clear();
            for (const auto* submitted : ctx.scenes)
                if (submitted) {
                    for (const auto& draw : submitted->draws())
                        _prepared_draws.push_back({draw.mesh.backend(), draw.mesh.bounds(), draw.batch.identity(),
                                                   draw.first, draw.count, draw.skin_first, draw.group_first,
                                                   draw.group_count, draw.skinned});
                    _prepared_groups.insert(_prepared_groups.end(), submitted->instance_groups().begin(),
                                            submitted->instance_groups().end());
                }
        } else if (!reuse) {
            // The unchanged identity/revision proves a persistent layout without
            // a second descriptor per draw. Larger resubmissions rebuild instead.
            std::vector<PreparedDraw>().swap(_prepared_draws);
            std::vector<Scene3D::InstanceGroup>().swap(_prepared_groups);
        }
        _prepared_keys = keys;
        _prepared_total = total;
        _prepared_valid = true;
    } else {
        std::vector<PreparedBatch>().swap(_prepared_batches);
        std::vector<PreparedDraw>().swap(_prepared_draws);
        std::vector<Scene3D::InstanceGroup>().swap(_prepared_groups);
    }
    stats.prepared_reused = reuse ? 1u : 0u;
    stats.prepared_draws = static_cast<u32>(_refs.size());
    stats.prepared_layout_bytes = layout_bytes;
    stats.prepared_cache_bytes = sizeof(_prepared_keys) + sizeof(_prepared_batches) + sizeof(_prepared_draws) +
                                 sizeof(_prepared_groups) + sizeof(_prepared_total) + sizeof(_prepared_valid) +
                                 sizeof(_ref_frustums) + sizeof(_ref_whole_frustums) + sizeof(_ref_update_keys) +
                                 sizeof(_live_ref_updates) + sizeof(_direct_ref_updates) + sizeof(_ref_update_cull) +
                                 sizeof(_ref_update_valid) + sizeof(_ref_update_shadows) + sizeof(_direct_bound_slots) +
                                 sizeof(_direct_bound_spheres) + _prepared_batches.capacity() * sizeof(PreparedBatch) +
                                 _prepared_draws.capacity() * sizeof(PreparedDraw) +
                                 _prepared_groups.capacity() * sizeof(Scene3D::InstanceGroup);
    JobSystem* jobs = _owner->_jobs && total >= parallel_from ? _owner->_jobs : nullptr;
    const auto each_task = [&](const std::function<void(Piece&)>& body) {
        const auto run = [&](u32 t) {
            for (u32 p = _tasks[t]; p < _tasks[t + 1]; ++p) {
                body(_pieces[p]);
            }
        };
        if (jobs && _tasks.size() > 2) {
            jobs->parallel_for(static_cast<i32>(_tasks.size() - 1), [&](i32 t) { run(static_cast<u32>(t)); });
        } else {
            for (u32 t = 0; t + 1 < _tasks.size(); ++t) {
                run(t);
            }
        }
    };

    // What the camera sees, and what only the sun does and may cast a shadow
    // into view (its sphere swept down the light, through the shadow area,
    // reaching the camera's view): each copy's sphere against the planes.
    const Vec3f down = ctx.shadows ? normalize(lights.sun.direction) * -1.0f : Vec3f{};
    const shadow_reach::Ray sun_ray{lights.shadow_area, down};
    _visible.resize(total);
    // Local-light selection precedes this cull. Only keep bounds when a local/moon view
    // needs them, and only for its caster draws; no second transform/skin-bound pass.
    const bool portal_bounds = (ctx.shadows && ctx.portal_sun.shadow_count != 0) || !ctx.portal_lamp_views.empty();
    const bool local_bounds = !_local_views.empty() || portal_bounds;
    u32 scratch = 0;
    if (local_bounds)
        for (u32 p = 0; p < _pieces.size();) {
            const Piece& span = _pieces[p];
            DrawRef& ref = _refs[span.ref];
            if (span.resident_end && ref.direct) {
                // A claimed direct run already has all of its current spheres.
                p = span.resident_end;
                continue;
            }
            if (!ref.cached_spheres && ref.scene == 0 && casts_into_local(ref.draw->material)) {
                ref.sphere_first = scratch;
                scratch += ref.draw->count;
            }
            const u32 r = span.ref;
            do {
                ++p;
            } while (p < _pieces.size() && _pieces[p].ref == r);
        }
    // When a formerly streamed batch becomes cached, release its old scratch
    // capacity instead of quietly retaining a second full array. Hysteresis avoids
    // shrinking on ordinary frame-to-frame changes; no previous contents are needed.
    if (_bounds_cache_grew && _world_spheres.capacity() > std::max<std::size_t>(2ull * scratch, 4096))
        std::vector<Vec4f>(scratch).swap(_world_spheres);
    else
        _world_spheres.resize(scratch);
    stats.bounds_scratch_bytes = _world_spheres.capacity() * sizeof(Vec4f);
    if (any_levels) {
        _level_of.resize(total);
    }
    // A camera-inside cell has the same result for every single-level copy.
    // Keep refinement when another consumer needs its sphere, level or cascade bits.
    const auto camera_range = [&](const Piece& piece) {
        if (piece.group == ~0u)
            return false;
        const DrawRef& ref = _refs[piece.ref];
        const CullGroup& group = _cull_groups[piece.group];
        return group.camera == 2 && ref.levels == 1 && !ref.clustered && !ref.skinned &&
               (!ref.caster || ctx.cascades <= 1) &&
               (!local_bounds || ref.cached_spheres || ref.scene != 0 || !casts_into_local(ref.draw->material) ||
                (!group.local_mask && !portal_bounds));
    };
    // Inactive slots are never consumed. Clear each active prefix on every
    // render, including when a later view enables more levels or cascades.
    const auto clear_counts = [&](auto&& counts, u32 active) {
        if (active == 1)
            counts[0] = 0;
        else
            std::fill_n(counts.begin(), active, 0u);
    };
    const u32 counter_cascades = ctx.cascades;
    const bool camera_only = !any_levels && !ctx.shadows && ctx.cascades == 0;
    const auto classify = [&]<bool fast>(Piece& piece) {
        const PieceResult result = piece_result(piece);
        const DrawRef& ref = _refs[piece.ref];
        const CullGroup* group = piece.group != ~0u ? &_cull_groups[piece.group] : nullptr;
        const u8 camera = group ? group->camera : ref.frustum ? 1 : 2;
        const u8 sun_mask = group ? group->sun_mask : static_cast<u8>((1u << ctx.cascades) - 1);
        const bool save_bounds = local_bounds && !ref.cached_spheres && ref.scene == 0 &&
                                 casts_into_local(ref.draw->material) && (!group || group->local_mask || portal_bounds);
        result.camera_tests() = camera == 1 ? piece.end - piece.begin : 0;
        result.bounds_tests() = 0;
        clear_counts(result.seen(), ref.levels);
        clear_counts(result.extra(), ref.levels);
        for (u32 k = 0; k < counter_cascades; ++k)
            clear_counts(result.cascade(k), ref.levels);
        if (camera_range(piece)) {
            std::fill_n(_visible.begin() + piece.flat, piece.end - piece.begin, camera_bit);
            result.seen()[0] = piece.end - piece.begin;
            return;
        }
        if (group && camera == 0 && sun_mask == 0 && group->local_mask == 0 && ctx.portal_sun.count == 0) {
            std::fill_n(_visible.begin() + piece.flat, piece.end - piece.begin, u8{0});
            if (any_levels)
                std::fill_n(_level_of.begin() + piece.flat, piece.end - piece.begin, u8{0});
            return;
        }
        // Resident, single-level copies already have current spheres for local
        // shadows. With no sun membership to produce, only camera bits remain:
        // preserve whole-range proofs and refine partial ranges four at a time.
        if (ref.cached_spheres && ref.levels == 1 && !ref.caster && !ref.skinned && !ref.clustered) {
            const u32 n = piece.end - piece.begin;
            u8* visible = _visible.data() + piece.flat;
            if (camera != 1) {
                std::fill_n(visible, n, camera == 2 ? camera_bit : u8{0});
                result.seen()[0] = camera == 2 ? n : 0;
                return;
            }
            u32 i = piece.begin;
            if (n >= 4) {
                const sphere_cull4::Test test{{ref.frustum->planes.data(), ref.frustum->count}, {}, 0, false};
                for (; piece.end - i >= 4; i += 4) {
                    const u32 mask = test.mask(ref.cached_spheres + i);
                    result.seen()[0] += static_cast<u32>(std::popcount(mask));
                    for (u32 k = 0; k < 4; ++k)
                        visible[i - piece.begin + k] = mask & (1u << k) ? camera_bit : u8{0};
                }
            }
            for (; i < piece.end; ++i) {
                const Vec4f& s = ref.cached_spheres[i];
                const bool seen = sphere_in(*ref.frustum, {s.x, s.y, s.z}, s.w);
                visible[i - piece.begin] = seen ? camera_bit : u8{0};
                result.seen()[0] += seen ? 1u : 0u;
            }
            return;
        }
        // These small subsets are per spatial piece, never per copy. Leave the
        // optional disengaged for the thousands of ordinary one-copy terrain draws.
        std::optional<std::array<GpuFrustum, max_shadow_cascades>> reach_planes;
        if (fast && group && ref.caster) {
            reach_planes.emplace();
            for (u32 k = 0; k < ctx.cascades; ++k)
                (*reach_planes)[k] = reach_subset(ctx.cascades > 1 ? ctx.slice_frustums[k] : ctx.frustums[ref.scene],
                                                  group->sun_reach_planes[k]);
        }
        const bool transform_bounds = camera == 1 || (ref.caster && sun_mask) || ref.levels > 1 || save_bounds;
        result.bounds_tests() = !ref.cached_spheres && (ref.skinned || transform_bounds) ? piece.end - piece.begin : 0;
        for (u32 i = piece.begin; i < piece.end; ++i) {
            Vec3f c{};
            f32 r = 0.0f, scale = 1.0f;
            if (ref.prepared_scales) {
                const auto& sphere = ref.cached_spheres[i];
                c = {sphere.x, sphere.y, sphere.z};
                r = sphere.w;
                scale = ref.prepared_scales[i];
            } else if (ref.skinned) {
                // A posed copy's bound is the sphere round its joints' moved spheres, never smaller than the mesh posed
                // (skin_sphere): the pose, not the mesh at rest. If no joint can be bounded, the rest bound stands.
                Vec3f centre = ref.center;
                f32 radius = ref.radius;
                skin_sphere(ref.mesh->skin_bounds, {ref.joints + ref.skin_first[i], ref.mesh->skin_bounds.size()},
                            centre, radius);
                scale = sphere_of(ref.instances[i].transform, centre, radius, c, r);
            } else if (ref.cached_spheres) {
                const Vec4f& sphere = ref.cached_spheres[i];
                c = {sphere.x, sphere.y, sphere.z};
                r = sphere.w;
            } else if (transform_bounds) {
                scale = sphere_of(ref.instances[i].transform, ref.center, ref.radius, c, r);
            }
            if (save_bounds)
                _world_spheres[ref.sphere_first + i] = {c.x, c.y, c.z, r};
            u32 level = 0;
            if (ref.levels > 1) {
                level = lod_level(lod[ref.scene], *ref.mesh, ref.levels, c, r, scale);
                _level_of[piece.flat + i - piece.begin] = static_cast<u8>(level);
            }
            const bool seen = camera == 2 || (camera == 1 && sphere_in(*ref.frustum, c, r));
            // With cascades, each takes the casters whose shadow reaches its
            // slice of the view (seen ones too: one far off isn't drawn into the near map).
            u8 members = 0;
            bool sun = false;
            // A seen copy in a single sun map needs no reach test; neither do non-casters.
            if (ref.caster && (ctx.cascades > 1 || !seen)) {
                shadow_reach::Sweep sweep{sun_ray, c, r};
                if (ctx.cascades > 1) {
                    const f32 leave = fast ? 0 : to_leave(area, c, down) + r;
                    for (u32 k = 0; k < ctx.cascades; ++k) {
                        if ((sun_mask & (1u << k)) &&
                            ((group && (group->sun_inside & (1u << k))) || sphere_in(ctx.cascade_frustums[k], c, r)) &&
                            (fast ? reach_in(reach_planes ? (*reach_planes)[k] : ctx.slice_frustums[k], sweep)
                                  : shadow_in(ctx.slice_frustums[k], c, r, down, leave))) {
                            members |= cascade_bit(k);
                        }
                    }
                }
                sun = !seen && (ctx.cascades > 1
                                    ? members != 0
                                    : (sun_mask & 1u) &&
                                          ((group && (group->sun_inside & 1u)) || sphere_in(ctx.light_frustum, c, r)) &&
                                          (ctx.sun_shared ||
                                           (fast ? reach_in(reach_planes ? (*reach_planes)[0] : *ref.frustum, sweep)
                                                 : shadow_in(*ref.frustum, c, r, down, to_leave(area, c, down) + r))));
            }
            _visible[piece.flat + i - piece.begin] = static_cast<u8>((seen ? camera_bit : sun ? sun_bit : 0) | members);
            result.seen()[level] += seen ? 1u : 0u;
            result.extra()[level] += sun ? 1u : 0u;
            for (u32 k = 0; k < ctx.cascades && ctx.cascades > 1; ++k) {
                result.cascade(k)[level] += in_cascade(members, k) ? 1u : 0u;
            }
        }
    };
    // Keep the original loop free of reach state when shadows are disabled.
    // Single-map draws without cells have no plane proofs or endpoint reuse; their
    // original loop is cheaper. Compile the reference separately, without per-copy flag branches.
    const auto classify_task = [&]<bool fast>(u32 t) {
        const u32 end = _tasks[t + 1];
        std::optional<sphere_cull4::Test> camera_test;
        const GpuFrustum* camera_frustum = nullptr;
        for (u32 p = _tasks[t]; p < end;) {
            const Piece& first = _pieces[p];
            const DrawRef& resident = _refs[first.ref];
            if (first.resident_end && resident.direct && resident.cached_spheres && !resident.caster) {
                // Admission is atomic for a source table. The compiled run proves
                // every member's kind, clip and contiguous source range; only its
                // current table/frustum needs resolving here, not one DrawRef each.
                const u32 n = first.resident_end - p, stride = 6 + 2 * ctx.cascades;
                u32* results = _piece_results.data() + first.result;
                u8* visible = _visible.data() + first.flat;
                const Vec4f* spheres = resident.cached_spheres + first.begin;
                const auto store = [&]<bool compact>(u32 i, bool seen) {
                    if constexpr (!compact) {
                        u32* row = results + i * stride;
                        row[0] = resident.frustum ? 1u : 0u;
                        row[1] = 0;
                        row[2] = seen ? 1u : 0u;
                        row[3] = 0;
                        if (ctx.cascades)
                            std::fill_n(row + 6, ctx.cascades, 0u);
                    }
                    visible[i] = seen ? camera_bit : u8{0};
                };
                const auto run = [&]<bool compact>() {
                    u32 i = 0;
                    if (!resident.frustum) {
                        for (; i < n; ++i)
                            store.template operator()<compact>(i, true);
                    } else {
                        if constexpr (sphere_cull4::available) {
                            if (camera_frustum != resident.frustum) {
                                camera_test.emplace(std::span{resident.frustum->planes.data(), resident.frustum->count},
                                                    Vec3f{}, 0, false);
                                camera_frustum = resident.frustum;
                            }
                            for (; n - i >= 4; i += 4) {
                                const u32 mask = camera_test->mask(spheres + i);
                                for (u32 k = 0; k < 4; ++k)
                                    store.template operator()<compact>(i + k, (mask & (1u << k)) != 0);
                            }
                        }
                        for (; i < n; ++i) {
                            const Vec4f& sphere = spheres[i];
                            store.template operator()<compact>(
                                i, sphere_in(*resident.frustum, {sphere.x, sphere.y, sphere.z}, sphere.w));
                        }
                    }
                };
                // The compact prefix consumes visibility directly; no later
                // consumer needs these resident pieces' count/offset rows.
                if (camera_only)
                    run.template operator()<true>();
                else
                    run.template operator()<false>();
                p = first.resident_end;
                continue;
            }
            Piece& piece = _pieces[p++];
            if constexpr (fast) {
                if (piece.group != ~0u || ctx.cascades > 1)
                    classify.operator()<true>(piece);
                else
                    classify.operator()<false>(piece);
            } else {
                classify.operator()<false>(piece);
            }
        }
    };
    const auto classify_tasks = [&]<bool fast>() {
        if (jobs && _tasks.size() > 2)
            jobs->parallel_for(static_cast<i32>(_tasks.size() - 1),
                               [&](i32 t) { classify_task.operator()<fast>(static_cast<u32>(t)); });
        else
            for (u32 t = 0; t + 1 < _tasks.size(); ++t)
                classify_task.operator()<fast>(t);
    };
    if (ctx.shadows && (!_cull_groups.empty() || ctx.cascades > 1))
        classify_tasks.operator()<true>();
    else
        classify_tasks.operator()<false>();
    // Each draw's copies: by level, and in each those seen, then those only the sun sees.
    u32 written = 0, retained_written = 0, listed = 0, visible_total = 0;
    const auto account_piece = [&](const Piece& piece) {
        const PieceResult result = piece_result(piece);
        stats.camera_instance_tests += result.camera_tests();
        stats.bounds_instance_tests += result.bounds_tests();
        if (camera_range(piece))
            stats.camera_range_accepted += piece.end - piece.begin;
        if (piece.group != ~0u && _cull_groups[piece.group].camera == 0)
            stats.camera_group_rejected += piece.end - piece.begin;
    };
    if (camera_only) {
        _retained_visible.resize(static_cast<std::size_t>(stats.retained_instances));
        // Pieces are contiguous by ref. Consume each ref's counts and assign
        // its offsets while those pieces are still hot, instead of revisiting
        // both large arrays for clearing, reduction, prefixes and statistics.
        u32 p = 0;
        for (u32 r = 0; r < _refs.size();) {
            const Piece& span = _pieces[p];
            if (span.resident_end && _refs[r].direct) {
                // A compiled span contains consecutive independent one-copy
                // refs with contiguous table rows and no spatial groups. The
                // byte decisions are also their complete counts and indices.
                const u32 n = span.resident_end - p;
                const DrawRef& first = _refs[r];
                const u32 source_first = first.retained_first;
                const u8* visible = _visible.data() + span.flat;
                u32* counts = first.level_first;
                const u32 start = retained_written;
                stats.camera_instance_tests += first.frustum ? n : 0u;
                for (u32 i = 0; i < n; ++i) {
                    const u32 seen = (visible[i] & camera_bit) != 0;
                    counts[3 * i] = retained_written;
                    counts[3 * i + 1] = seen;
                    counts[3 * i + 2] = 0;
                    // Space is reserved for every retained input. A rejected
                    // row writes the next unused slot; only accepted rows
                    // advance it, preserving the exact stable index stream.
                    _retained_visible[retained_written] = source_first + i;
                    retained_written += seen;
                }
                const u32 seen = retained_written - start;
                visible_total += seen;
                stats.lod_copies_by_level[0] += seen;
                r += n;
                p = span.resident_end;
                continue;
            }
            const u32 first = p;
            u32 seen = 0;
            for (; p < _pieces.size() && _pieces[p].ref == r; ++p) {
                const Piece& piece = _pieces[p];
                const PieceResult result = piece_result(piece);
                account_piece(piece);
                seen += result.seen()[0];
            }
            DrawRef& ref = _refs[r];
            u32& cursor = ref.retained != ~0u ? retained_written : written;
            ref.out_first() = ref.level_first[0] = cursor;
            ref.out_count() = ref.level_seen[0] = seen;
            ref.out_extra() = ref.level_extra[0] = 0;
            cursor += seen;
            stats.lod_copies_by_level[0] += seen;
            visible_total += seen;
            stats.skinned_copies += ref.skinned ? seen : 0u;
            u32 at = ref.out_first();
            for (u32 q = first; q < p; ++q) {
                Piece& piece = _pieces[q];
                const PieceResult result = piece_result(piece);
                result.out()[0] = at;
                result.out_extra()[0] = cursor;
                if (ref.retained != ~0u) {
                    if (result.seen()[0] == piece.end - piece.begin) {
                        std::iota(_retained_visible.begin() + at, _retained_visible.begin() + at + result.seen()[0],
                                  ref.retained_first + piece.begin);
                    } else {
                        u32 to = at;
                        for (u32 i = piece.begin; i < piece.end; ++i)
                            if (_visible[piece.flat + i - piece.begin] & camera_bit)
                                _retained_visible[to++] = ref.retained_first + i;
                    }
                }
                at += result.seen()[0];
            }
            ++r;
        }
    } else if (!any_levels && _pieces.size() == _refs.size()) {
        // Every nonempty draw owns at least one piece. With exactly one each, its counts are already final.
        // Count each cascade's list first so one forward pass can assign all offsets in source order.
        std::array<u32, max_shadow_cascades> next{};
        if (ctx.cascades > 1) {
            for (const Piece& piece : _pieces) {
                const PieceResult result = piece_result(piece);
                for (u32 k = 0; k < ctx.cascades; ++k)
                    next[k] += result.cascade(k)[0];
            }
            for (u32 k = 0; k < ctx.cascades; ++k) {
                const u32 count = next[k];
                next[k] = listed;
                listed += count;
            }
        }
        for (const Piece& piece : _pieces) {
            account_piece(piece);
            DrawRef& ref = _refs[piece.ref];
            const PieceResult result = piece_result(piece);
            u32& cursor = ref.retained != ~0u ? retained_written : written;
            const u32 seen = result.seen()[0], extra = result.extra()[0];
            ref.out_first() = result.out()[0] = cursor;
            ref.out_count() = seen;
            ref.out_extra() = extra;
            result.out_extra()[0] = cursor + seen;
            cursor += seen + extra;
            visible_total += seen;
            stats.lod_copies_by_level[0] += seen;
            stats.skinned_copies += ref.skinned ? seen : 0u;
            for (u32 k = 0; k < ctx.cascades; ++k) {
                const u32 count = result.cascade(k)[0];
                ref.cascade_first[k] = ref.cascade_level_first[k][0] = result.cascade_out(k)[0] = next[k];
                ref.cascade_count[k] = ref.cascade_level_count[k][0] = count;
                next[k] += count;
            }
        }
    } else {
        for (DrawRef& ref : _refs) {
            ref.out_count() = ref.out_extra() = 0;
            clear_counts(std::span{ref.cascade_count, ctx.cascades}, ctx.cascades);
            clear_counts(std::span{ref.level_seen, ref.levels}, ref.levels);
            clear_counts(std::span{ref.level_extra, ref.levels}, ref.levels);
            for (u32 k = 0; k < counter_cascades; ++k)
                clear_counts(ref.cascade_level_count[k], ref.levels);
        }
        for (const Piece& piece : _pieces) {
            const PieceResult result = piece_result(piece);
            account_piece(piece);
            DrawRef& ref = _refs[piece.ref];
            for (u32 l = 0; l < ref.levels; ++l) {
                ref.level_seen[l] += result.seen()[l];
                ref.level_extra[l] += result.extra()[l];
                for (u32 k = 0; k < ctx.cascades; ++k) {
                    ref.cascade_level_count[k][l] += result.cascade(k)[l];
                }
            }
        }
        for (DrawRef& ref : _refs) {
            u32& cursor = ref.retained != ~0u ? retained_written : written;
            ref.out_first() = cursor;
            for (u32 l = 0; l < ref.levels; ++l) {
                ref.level_first[l] = cursor;
                cursor += ref.level_seen[l] + ref.level_extra[l];
                if (ref.levels > 1) {
                    ref.out_count() += ref.level_seen[l];
                    ref.out_extra() += ref.level_extra[l];
                }
                ctx.stats.lod_copies_by_level[l] += ref.level_seen[l];
            }
        }
        // The cascades' lists, a cascade's after another's: within one, the casters' runs follow on from draw to draw,
        // so that the shadow pass draws those of one pipeline and mesh together.
        for (u32 k = 0; k < ctx.cascades && ctx.cascades > 1; ++k)
            for (DrawRef& ref : _refs) {
                ref.cascade_first[k] = listed;
                for (u32 l = 0; l < ref.levels; ++l) {
                    ref.cascade_level_first[k][l] = listed;
                    listed += ref.cascade_level_count[k][l];
                    ref.cascade_count[k] += ref.cascade_level_count[k][l];
                }
            }
        {
            u32 current = ~0u;
            std::array<u32, max_mesh_levels> seen{}, extra{};
            std::array<std::array<u32, max_mesh_levels>, max_shadow_cascades> in_list{};
            for (Piece& piece : _pieces) {
                const PieceResult result = piece_result(piece);
                if (piece.ref != current) {
                    current = piece.ref;
                    clear_counts(seen, _refs[current].levels);
                    clear_counts(extra, _refs[current].levels);
                    for (u32 k = 0; k < counter_cascades; ++k)
                        clear_counts(in_list[k], _refs[current].levels);
                }
                const DrawRef& ref = _refs[piece.ref];
                for (u32 l = 0; l < ref.levels; ++l) {
                    result.out()[l] = ref.level_first[l] + seen[l];
                    result.out_extra()[l] = ref.level_first[l] + ref.level_seen[l] + extra[l];
                    seen[l] += result.seen()[l];
                    extra[l] += result.extra()[l];
                    for (u32 k = 0; k < ctx.cascades; ++k) {
                        result.cascade_out(k)[l] = ref.cascade_level_first[k][l] + in_list[k][l];
                        in_list[k][l] += result.cascade(k)[l];
                    }
                }
            }
        }
        for (const DrawRef& ref : _refs) {
            visible_total += ref.out_count();
            stats.skinned_copies += ref.skinned ? ref.out_count() : 0u;
        }
    }
    stats.culled = total - visible_total;
    if (any_skinned) {
        stats.skin_matrices = joint_total;
    }
    if (ctx.taa) {
        // This frame's joints are the next frame's past (the record is swapped in resolve_history); the matrices are
        // kept whole, so that a copy's range there needs no copying of its own and copies sharing one range share it
        // there too.
        GpuCopyHistory& record = view->_taa_now;
        record.joints.clear();
        if (any_skinned) {
            record.joints.reserve(joint_total);
            for (u32 s = 0; s < 2; ++s) {
                if (ctx.scenes[s]) {
                    record.joints.insert(record.joints.end(), ctx.scenes[s]->joint_matrices().begin(),
                                         ctx.scenes[s]->joint_matrices().end());
                }
            }
        }
        match_copies(ctx, jobs, any_skinned);
    }
    if (any_clusters) {
        if (_gpu_clusters && ctx.scene.debug.gpu_culling)
            ensure_cluster_pipelines(!ctx.geometry_only && !ctx.surface_only && ctx.scene.lod.occlusion.enabled);
        ctx.gpu_clusters = _gpu_clusters && ctx.scene.debug.gpu_culling;
        ctx.occlusion = !ctx.geometry_only && !ctx.surface_only && ctx.gpu_clusters &&
                        ctx.scene.lod.occlusion.enabled && _occlusion_available;
        cut_clusters(ctx, _owner->_jobs);
        if (!ctx.gpu_clusters) {
            ctx.occlusion = false;
        }
    }
    if (!ctx.geometry_only && !ctx.surface_only && ctx.scene.lod.occlusion.enabled && !ctx.occlusion &&
        !ctx.occlusion_said) {
        warn_once(_occlusion_warned, "3D: occlusion culling asked for, but it needs Lod3D::enabled and gpu_culling, "
                                     "clustered meshes, and a device that can: off");
    }

    if (camera_only)
        _retained_visible.resize(retained_written);
    if (retained_written) {
        _retained_visible.resize(retained_written);
        if (!camera_only)
            each_task([&](Piece& piece) {
                const PieceResult result = piece_result(piece);
                const DrawRef& ref = _refs[piece.ref];
                if (ref.retained == ~0u)
                    return;
                u32 at = result.out()[0], extra = result.out_extra()[0];
                if (ref.levels == 1 && result.seen()[0] == piece.end - piece.begin) {
                    std::iota(_retained_visible.begin() + at, _retained_visible.begin() + at + result.seen()[0],
                              ref.retained_first + piece.begin);
                    return;
                }
                for (u32 i = piece.begin; i < piece.end; ++i) {
                    const u8 v = _visible[piece.flat + i - piece.begin];
                    if (v & in_view_bits)
                        _retained_visible[(v & camera_bit) ? at++ : extra++] = ref.retained_first + i;
                }
            });
        const u32 bytes = retained_written * static_cast<u32>(sizeof(u32));
        ensure_buffer(_retained_indices, bytes, min_caster_list_buffer);
        _device->upload_storage_buffer(_retained_indices->handle(), 0, bytes, _retained_visible.data(), true);
        stats.retained_index_bytes = bytes;
    }
    // Compile only live upload work. Whole resident runs need no per-piece
    // callback, and empty pieces or transparent refs belong to other schedules.
    _pack_pieces.clear();
    _pack_tasks.assign(1, 0);
    u32 copy_total = 0, in_copy_task = 0;
    if (written) {
        for (u32 p = 0; p < _pieces.size();) {
            const Piece& piece = _pieces[p];
            const DrawRef& ref = _refs[piece.ref];
            if (piece.resident_end && ref.direct) {
                p = piece.resident_end;
                continue;
            }
            const u32 index = p++;
            if (ref.retained != ~0u || ref.out_count() + ref.out_extra() == 0)
                continue;
            if (ref.draw->material.blend == Blend3D::Alpha || ref.draw->material.blend == Blend3D::Additive) {
                if (piece.begin == 0)
                    _pack_pieces.push_back({index, true});
                continue;
            }
            const PieceResult result = piece_result(piece);
            u32 copies = 0;
            for (u32 level = 0; level < ref.levels; ++level)
                copies += result.seen()[level] + result.extra()[level];
            if (!copies)
                continue;
            _pack_pieces.push_back({index, false});
            copy_total += copies;
            in_copy_task += copies;
            if (in_copy_task >= chunk) {
                _pack_tasks.push_back(static_cast<u32>(_pack_pieces.size()));
                in_copy_task = 0;
            }
        }
        if (_pack_tasks.back() != _pack_pieces.size())
            _pack_tasks.push_back(static_cast<u32>(_pack_pieces.size()));
    }
    layout_bytes +=
        _pack_pieces.capacity() * sizeof(PackPiece) + _pack_tasks.capacity() * sizeof(u32) - previous_pack_bytes;
    if (layout_bytes > 16 * 1024 * 1024) {
        layout_bytes -= ref_update_bytes();
        discard_ref_updates();
    }
    stats.prepared_layout_bytes = layout_bytes;
    if (layout_bytes > 16 * 1024 * 1024)
        _prepared_valid = false;
    _main_order.clear();
    // Pack transparent copies by camera depth; the main pass merges their order across every ref and sprite.
    // Baked probes once a copy: for copies no larger than baked_probes_per_copy probe spacings (the smallest of the
    // grid's three), their spheres for probe_copies_pass.
    _probe_jobs.clear();
    _probe_copies_streamed = false;
    ctx.probe_copies = ctx.baked && ctx.baked->probe_depth > 0 && ctx.scene.baked_probes_per_copy > 0.0f &&
                       ensure_probe_copy_pipeline();
    if (ctx.probe_copies) {
        const Vec3f size = ctx.baked->probe_area.size();
        const Vec3f count{f32(ctx.baked->probes.width()), f32(ctx.baked->probes.height()), f32(ctx.baked->probe_depth)};
        const Vec3f spacing{size.x / std::max(count.x - 1, 1.0f), size.y / std::max(count.y - 1, 1.0f),
                            size.z / std::max(count.z - 1, 1.0f)};
        ctx.probe_limit = ctx.scene.baked_probes_per_copy * std::min({spacing.x, spacing.y, spacing.z});
        if (written > 0)
            _probe_spheres.assign(written, Vec4f{0, 0, 0, std::numeric_limits<f32>::infinity()});
    }
    if (written > 0) {
        const u32 bytes = static_cast<u32>(written * sizeof(GpuInstance3D));
        ensure_buffer(_instances, bytes, min_instance_buffer,
                      SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ |
                          (_gpu_clusters ? SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ : 0u));
        if (ctx.taa) {
            _taa_ordered.resize(written);
        }
        if (any_skinned) {
            _skin_ordered.resize(written);
            if (ctx.taa) {
                _skin_prev_ordered.resize(written);
            }
        }
        if (ctx.prepared)
            _preparation_rows.resize(written);
        const auto write = [&](const DrawRef& ref, const MeshInstance3D& instance, u8* out, u32 at, u32 flat) {
            if (ctx.taa) {
                _taa_ordered[at] = _taa_prev[flat]; // each copy's own slot: safe from the workers
            }
            if (ctx.probe_copies) { // (a posed copy's at rest: where its root is)
                Vec3f c;
                f32 r;
                sphere_of(instance.transform, ref.center, ref.radius, c, r);
                _probe_spheres[at] = {c.x, c.y, c.z, r};
            }
            if (any_skinned) {
                // The copy's first joint matrix in the frame's buffer (0 for a copy that has none), in its place among
                // the instances.
                _skin_ordered[at] = ref.skinned ? ref.joint_base + ref.skin_first[&instance - ref.instances] : 0u;
                if (ctx.taa) {
                    _skin_prev_ordered[at] = ref.skinned ? _taa_prev_joint[flat] : ~0u;
                }
            }
            if (ctx.prepared) {
                _preparation_rows[at] = ref.prepared_first + static_cast<u32>(&instance - ref.instances);
            } else {
                const GpuInstance3D g = pack_instance(instance, ref.draw->material.base_color_linear(), ref.draw->clip);
                std::memcpy(out + static_cast<std::size_t>(at) * sizeof(GpuInstance3D), &g, sizeof(g));
            }
        };
        const std::function<void(std::span<u8>)> fill = [&](std::span<u8> out) {
            const auto copy_piece = [&](u32 p) {
                const Piece& piece = _pieces[p];
                const PieceResult result = piece_result(piece);
                const DrawRef& ref = _refs[piece.ref];
                std::array<u32, max_mesh_levels> at{}, at_extra{};
                std::copy(result.out().begin(), result.out().end(), at.begin());
                std::copy(result.out_extra().begin(), result.out_extra().end(), at_extra.begin());
                if (ref.levels == 1 && result.seen()[0] == piece.end - piece.begin) {
                    for (u32 i = piece.begin; i < piece.end; ++i)
                        write(ref, ref.instances[i], out.data(), at[0]++, piece.flat + i - piece.begin);
                    return;
                }
                for (u32 i = piece.begin; i < piece.end; ++i) {
                    const u8 v = _visible[piece.flat + i - piece.begin];
                    if ((v & in_view_bits) != 0) {
                        const u32 level = ref.levels > 1 ? _level_of[piece.flat + i - piece.begin] : 0u;
                        write(ref, ref.instances[i], out.data(), (v & camera_bit) ? at[level]++ : at_extra[level]++,
                              piece.flat + i - piece.begin);
                    }
                }
            };
            const auto run = [&](u32 task) {
                for (u32 at = _pack_tasks[task]; at < _pack_tasks[task + 1]; ++at)
                    if (!_pack_pieces[at].alpha)
                        copy_piece(_pack_pieces[at].piece);
            };
            if (_owner->_jobs && copy_total >= parallel_from && _pack_tasks.size() > 2)
                _owner->_jobs->parallel_for(static_cast<i32>(_pack_tasks.size() - 1),
                                            [&](i32 task) { run(static_cast<u32>(task)); });
            else
                for (u32 task = 0; task + 1 < _pack_tasks.size(); ++task)
                    run(task);
            for (const PackPiece& work : _pack_pieces) {
                if (!work.alpha)
                    continue;
                const Piece& first = _pieces[work.piece];
                const DrawRef& ref = _refs[first.ref];
                const auto& camera = ctx.scenes[ref.scene]->camera;
                const Vec3f eye = camera.position, forward = camera.forward();
                _sorted.clear();
                const u32 flat = first.flat;
                for (u32 i = 0; i < ref.draw->count; ++i) {
                    if (_visible[flat + i] & camera_bit) {
                        const Mat4f& t = ref.instances[i].transform;
                        _sorted.push_back({dot(t.apply(ref.center) - eye, forward), i});
                    }
                }
                std::stable_sort(_sorted.begin(), _sorted.end(),
                                 [](const auto& a, const auto& b) { return a.first > b.first; });
                u32 at = ref.out_first();
                for (const auto& [d, i] : _sorted) {
                    if (ctx.surface_stage != SurfaceStage3D::Opaque)
                        _main_order.push_back({first.ref, at, 1, ref.scene, d, false, true});
                    write(ref, ref.instances[i], out.data(), at++, flat + i);
                }
            }
        };
        const auto detach_instances = [&] {
            if (_instances == _local_instances) {
                _instances = std::move(_spare_instances);
                ensure_buffer(_instances, bytes, min_instance_buffer,
                              SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ |
                                  (_gpu_clusters ? SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ : 0u));
            }
        };
        bool reused_upload = false;
        if (ctx.prepared) {
            fill({}); // mapping, sorting and per-view history offsets only
            auto& prepared = *ctx.prepared;
            reused_upload = prepared.upload_generation && prepared.upload_generation == _instance_generation &&
                            prepared.uploaded_rows == _preparation_rows;
            if (reused_upload) {
                ++stats.shared_uploads;
                stats.shared_instance_bytes += bytes;
            } else {
                const std::function<void(std::span<u8>)> copy = [&](std::span<u8> out) {
                    const auto part = [&](u32 begin, u32 end) {
                        for (u32 at = begin; at < end; ++at)
                            std::memcpy(out.data() + std::size_t(at) * sizeof(GpuInstance3D),
                                        &prepared.records[_preparation_rows[at]], sizeof(GpuInstance3D));
                    };
                    constexpr u32 chunk = 1024;
                    if (jobs && written >= 2048)
                        jobs->parallel_for(static_cast<i32>((written + chunk - 1) / chunk), [&](i32 n) {
                            const u32 begin = static_cast<u32>(n) * chunk;
                            part(begin, std::min(begin + chunk, written));
                        });
                    else
                        part(0, written);
                };
                detach_instances();
                _device->upload_storage_buffer(_instances->handle(), 0, bytes, nullptr, true, &copy);
                ++_instance_generation;
                stats.instance_upload_bytes += bytes;
                prepared.upload_generation = _instance_generation;
                if (_preparation_rows.capacity() <= prepared.records.size())
                    prepared.uploaded_rows.swap(_preparation_rows);
                else
                    prepared.uploaded_rows.assign(_preparation_rows.begin(), _preparation_rows.end());
            }
            stats.preparation_cpu_bytes = prepared.cpu_bytes();
            stats.preparation_scratch_bytes = _preparation_rows.capacity() * sizeof(u32);
        } else {
            // Cycled: earlier draws retain their own backing storage.
            detach_instances();
            _device->upload_storage_buffer(_instances->handle(), 0, bytes, nullptr, true, &fill);
            ++_instance_generation;
            stats.instance_upload_bytes += bytes;
        }

        // Skinned copies: the frame's joint matrices (both scenes', straight into the upload memory) and each copy's
        // first one, in the places the instances are. One buffer each for the frame, grown as the previous ones are: no
        // upload per draw.
        if (any_skinned) {
            upload_joints(ctx);
            const u32 offset_bytes = written * static_cast<u32>(sizeof(u32));
            ensure_buffer(_joint_offsets, offset_bytes, min_caster_list_buffer);
            if (!reused_upload || !ctx.prepared || !ctx.prepared->offsets_generation ||
                ctx.prepared->offsets_generation != _offsets_generation) {
                _device->upload_storage_buffer(_joint_offsets->handle(), 0, offset_bytes, _skin_ordered.data(), true);
                ++_offsets_generation;
                if (ctx.prepared)
                    ctx.prepared->offsets_generation = _offsets_generation;
            }
            if (ctx.taa) {
                // Last frame's matrices, as the record holds them (whole), and where each copy's own start in them.
                const std::vector<Mat4f>& past = view->_taa_last.joints;
                const Mat4f none{};
                const u32 past_bytes = static_cast<u32>(std::max<std::size_t>(past.size(), 1) * sizeof(Mat4f));
                ensure_buffer(_previous_joints, past_bytes, min_joint_buffer);
                _device->upload_storage_buffer(_previous_joints->handle(), 0, past_bytes,
                                               past.empty() ? &none : past.data(), /*cycle=*/true);
                ensure_buffer(_previous_joint_offsets, offset_bytes, min_caster_list_buffer);
                _device->upload_storage_buffer(_previous_joint_offsets->handle(), 0, offset_bytes,
                                               _skin_prev_ordered.data(), /*cycle=*/true);
            }
        }

        // Temporal anti-aliasing: each copy's matrix of the frame before, in the same places (the velocity pre-pass
        // reads it).
        if (ctx.taa) {
            const u32 previous_bytes = written * static_cast<u32>(sizeof(Mat4f));
            ensure_buffer(_previous, previous_bytes, min_previous_buffer);
            _device->upload_storage_buffer(_previous->handle(), 0, previous_bytes, _taa_ordered.data(), /*cycle=*/true);
        }
        if (ctx.probe_copies) {
            const u32 sphere_bytes = written * static_cast<u32>(sizeof(Vec4f));
            ensure_buffer(_probe_sphere_buffer, sphere_bytes, 4096);
            _device->upload_storage_buffer(_probe_sphere_buffer->handle(), 0, sphere_bytes, _probe_spheres.data(),
                                           /*cycle=*/true);
            ensure_buffer(_probe_copy_buffer, written * 64u, 16384,
                          SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE);
            _probe_jobs.push_back({_probe_copy_buffer->handle(), ~0u, 0, written});
            _probe_copies_streamed = true;
        }
    }
    // Temporal anti-aliasing over retained tables: each table's rows of the frame before (the copy matching's, the same
    // matrices the streamed copies' buffer has, each in its row), cycled: each view's render its own.
    if (ctx.taa && _taa_retained_available) {
        _previous_work.clear();
        u32 flat = 0;
        // Adjacent draws often occupy consecutive rows of the same table. A streamed draw or a gap in either
        // address space breaks the range. Keep draw order within a table when several draws share its rows.
        for (const DrawRef& ref : _refs) {
            const u32 count = ref.copies;
            if (ref.retained != ~0u) {
                auto* tail = _previous_work.empty() ? nullptr : &_previous_work.back();
                if (tail && tail->table == ref.retained && tail->row + tail->count == ref.retained_first &&
                    tail->flat + tail->count == flat)
                    tail->count += count;
                else
                    _previous_work.push_back({ref.retained, ref.retained_first, flat, count});
            }
            flat += count;
        }
        if (_previous_work.size() > 1)
            std::ranges::stable_sort(_previous_work, {}, &PreviousRange::table);
        for (std::size_t w = 0; w < _previous_work.size();) {
            RetainedTable& table = _retained[_previous_work[w].table];
            const std::size_t begin = w;
            while (w < _previous_work.size() && _previous_work[w].table == _previous_work[begin].table)
                ++w;
            const u32 rows = static_cast<u32>(table.buffer->size() / sizeof(GpuInstance3D));
            const u32 bytes = rows * static_cast<u32>(sizeof(Mat4f));
            if (!table.previous || table.previous->size() < bytes) {
                _retained_previous_bytes -= table.previous ? table.previous->size() : 0;
                table.previous = std::make_shared<GpuBuffer>(
                    _device->create_buffer(SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, nullptr, bytes));
                _retained_previous_bytes += bytes;
            }
            // Straight into the upload (rows no ref of this render reads are left as they come: never read).
            const std::function<void(std::span<u8>)> fill = [&](std::span<u8> out) {
                for (std::size_t k = begin; k < w; ++k) {
                    const auto& range = _previous_work[k];
                    std::memcpy(out.data() + std::size_t(range.row) * sizeof(Mat4f), _taa_prev.data() + range.flat,
                                std::size_t(range.count) * sizeof(Mat4f));
                }
            };
            _device->upload_storage_buffer(table.previous->handle(), 0, bytes, nullptr, /*cycle=*/true, &fill);
            stats.retained_previous_upload_bytes += bytes;
        }
    }
    stats.retained_previous_bytes = _retained_previous_bytes;
    // Baked probes once a copy, a retained table's: made again for a table whose records, bake or limit changed since.
    if (ctx.probe_copies) {
        _probe_table_spheres.clear();
        // (Only the refs of tables owed: a still scene's tables cost a look each, no list.)
        const auto made = [&](const RetainedTable& table) {
            return table.probes && table.probes_revision == table.revision && table.probes_bake == ctx.baked &&
                   table.probes_limit == ctx.probe_limit;
        };
        std::vector<std::array<u32, 2>> tables; // (table, ref)
        for (u32 r = 0; r < _refs.size(); ++r)
            if (_refs[r].retained != ~0u && !made(_retained[_refs[r].retained]))
                tables.push_back({_refs[r].retained, r});
        std::ranges::stable_sort(tables, {}, [](const std::array<u32, 2>& t) { return t[0]; });
        for (std::size_t w = 0; w < tables.size();) {
            const u32 slot = tables[w][0];
            const std::size_t begin = w;
            while (w < tables.size() && tables[w][0] == slot)
                ++w;
            RetainedTable& table = _retained[slot];
            const u32 rows = static_cast<u32>(table.buffer->size() / sizeof(GpuInstance3D));
            const u32 first = static_cast<u32>(_probe_table_spheres.size());
            _probe_table_spheres.resize(first + rows, Vec4f{0, 0, 0, std::numeric_limits<f32>::infinity()});
            for (std::size_t k = begin; k < w; ++k) {
                const DrawRef& ref = _refs[tables[k][1]];
                if (ref.cached_spheres)
                    std::copy_n(ref.cached_spheres, ref.draw->count,
                                _probe_table_spheres.begin() + first + ref.retained_first);
            }
            if (!table.probes || table.probes->size() < rows * 64u)
                table.probes = std::make_shared<GpuBuffer>(_device->create_buffer(
                    SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE, nullptr,
                    rows * 64u));
            table.probes_revision = ~0ull; // (made by probe_copies_pass)
            _probe_jobs.push_back({table.probes->handle(), slot, first, rows});
        }
        if (!_probe_table_spheres.empty()) {
            const u32 bytes = static_cast<u32>(_probe_table_spheres.size() * sizeof(Vec4f));
            ensure_buffer(_probe_table_sphere_buffer, bytes, 4096);
            _device->upload_storage_buffer(_probe_table_sphere_buffer->handle(), 0, bytes, _probe_table_spheres.data(),
                                           /*cycle=*/true);
        }
    }
    {
        // The cascades' lists: where each copy that casts into one went.
        if (ctx.cascades > 1 && listed > 0) {
            _caster_list.resize(listed);
            each_task([&](Piece& piece) {
                const PieceResult result = piece_result(piece);
                const DrawRef& ref = _refs[piece.ref];
                if (!ref.caster) {
                    return;
                }
                // A single copy needs no per-level scatter cursors. Seen and shadow-only copies each
                // start at the piece's first output when there is just one copy at level zero.
                if (ref.levels == 1 && piece.end == piece.begin + 1) {
                    const u8 v = _visible[piece.flat];
                    const u32 index = ref.retained != ~0u ? ref.retained_first + piece.begin
                                      : (v & camera_bit)  ? result.out()[0]
                                                          : result.out_extra()[0];
                    for (u32 k = 0; k < ctx.cascades; ++k)
                        if (in_cascade(v, k))
                            _caster_list[result.cascade_out(k)[0]] = index;
                    return;
                }
                std::array<u32, max_mesh_levels> at{}, at_extra{};
                std::copy(result.out().begin(), result.out().end(), at.begin());
                std::copy(result.out_extra().begin(), result.out_extra().end(), at_extra.begin());
                std::array<std::array<u32, max_mesh_levels>, max_shadow_cascades> to{};
                for (u32 k = 0; k < ctx.cascades; ++k)
                    std::copy(result.cascade_out(k).begin(), result.cascade_out(k).end(), to[k].begin());
                for (u32 i = piece.begin; i < piece.end; ++i) {
                    const u8 v = _visible[piece.flat + i - piece.begin];
                    if ((v & in_view_bits) == 0) {
                        continue;
                    }
                    const u32 level = ref.levels > 1 ? _level_of[piece.flat + i - piece.begin] : 0u;
                    const u32 index = (v & camera_bit) ? at[level]++ : at_extra[level]++;
                    for (u32 k = 0; k < ctx.cascades; ++k) {
                        if (in_cascade(v, k)) {
                            _caster_list[to[k][level]++] = ref.retained != ~0u ? ref.retained_first + i : index;
                        }
                    }
                }
            });
            const u32 list_bytes = listed * static_cast<u32>(sizeof(u32));
            ensure_buffer(_caster_lists, list_bytes, min_caster_list_buffer);
            _device->upload_storage_buffer(_caster_lists->handle(), 0, list_bytes, _caster_list.data(), /*cycle=*/true);
        }
    }
}

bool GpuRenderer3D::render_geometry(const GeometryTargets3D& targets, const Scene3D& scene, RenderDebugStats3D& stats) {
    return render_geometry_scene(targets, scene, stats, nullptr);
}
bool GpuRenderer3D::render_geometry_scene(const GeometryTargets3D& targets, const Scene3D& scene,
                                          RenderDebugStats3D& stats, GpuPreparedScene3D* prepared) {
    const auto* depth = dynamic_cast<const GpuTextureBackend*>(targets.depth.backend().get());
    const auto* normals = dynamic_cast<const GpuTextureBackend*>(targets.normals.backend().get());
    const auto valid = [&](const GpuTextureBackend* texture, SDL_GPUTextureFormat format,
                           SDL_GPUTextureUsageFlags usage) {
        return texture && texture->texture() && texture->texture().belongs_to(_device->handle()) &&
               texture->texture().format() == format && (texture->texture().usage() & usage) == usage;
    };
    if (!_capabilities.geometry_pass || targets.depth.array_layers() || targets.normals.array_layers() ||
        !valid(depth, SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
               SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER) ||
        !valid(normals, ao_normal_format, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER) ||
        depth->size() != normals->size())
        return false;
    if (!prepared)
        for (const auto& draw : scene.draws()) {
            if (pass_of(draw.material) != Pass::Opaque)
                continue;
            const auto* mesh = dynamic_cast<const GpuMesh3D*>(draw.mesh.backend().get());
            if (!mesh || !mesh->device || *mesh->device != _device->handle() || (draw.skinned && !_skinning_available))
                return false;
            if (draw.material.blend == Blend3D::Mask && draw.material.texture) {
                if (draw.material.texture == targets.depth || draw.material.texture == targets.normals)
                    return false; // an attachment cannot be sampled while this pass writes it
                const auto* texture = dynamic_cast<const GpuTextureBackend*>(draw.material.texture.backend().get());
                if (!texture || !texture->texture().belongs_to(_device->handle()) ||
                    draw.material.texture.array_layers())
                    return false;
            }
        }
    const auto waits = _device->idle_waits();
    const auto pipelines = _owner->_pipelines.size();
    collect_mesh_buffers();
    GpuView3D scratch;
    scratch._size = depth->size();
    FrameCtx ctx{&scratch, scene, stats};
    ctx.prepared = prepared;
    if (prepared && !preparation_live(prepared->frame))
        return false;
    ctx.geometry_only = true;
    _local_views.clear();
    _particle_batches.clear();
    setup_frame(ctx);
    cull_and_upload(ctx);
    order_draws(ctx);
    _owner->ensure_frame();
    _owner->flush_to_frame();
    ctx.commands = _owner->_frame->command_buffer();
    ctx.storage = _instances ? _instances->handle() : nullptr;
    ctx.joints = _joints ? _joints->handle() : nullptr;
    ctx.joint_offsets = _joint_offsets ? _joint_offsets->handle() : nullptr;
    _owner->retain(targets.depth);
    _owner->retain(targets.normals);
    cluster_pass_gpu(ctx, 0);
    SDL_GPUColorTargetInfo colour{};
    colour.texture = normals->texture().handle();
    colour.load_op = SDL_GPU_LOADOP_CLEAR;
    colour.store_op = SDL_GPU_STOREOP_STORE;
    colour.cycle = true;
    const auto depth_info = depth_target(depth->texture().handle(), SDL_GPU_STOREOP_STORE, true);
    bool complete = false;
    if (auto* pass = SDL_BeginGPURenderPass(ctx.commands, &colour, 1, &depth_info)) {
        complete = draw_geometry(ctx, pass, SDL_GPU_TEXTUREFORMAT_D32_FLOAT, false);
        SDL_EndGPURenderPass(pass);
        normals->bump_version();
        depth->bump_version();
    }
    resume_2d();
    stats.ao_draws = stats.ao_instances = 0;
    stats.pipelines_made = static_cast<u32>(_owner->_pipelines.size() - pipelines);
    stats.device_waits = static_cast<u32>(_device->idle_waits() - waits);
    return complete;
}

} // namespace kin::gpu
