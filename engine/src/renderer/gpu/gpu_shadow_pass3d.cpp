#include "gpu_device.hpp"
#include "gpu_draw3d.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_light_maps3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"
#include "gpu_shadow_mesh.hpp"
#include "gpu_visibility3d.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <kin/core/profile.hpp>
#include <optional>
#include <utility>

namespace kin::gpu {

namespace {

// A shadow map's projection is constant. Stock shaders can address each draw's
// run through first_instance instead of uploading the same 96-byte block for
// every draw. GpuDevice forces Vulkan/SPIR-V: gl_InstanceIndex includes that
// base there (SDL does not promise this for every shader language/backend).
// Surface shaders keep the original uniforms and zero-based instance IDs.
class ShadowUniforms {
public:
    ShadowUniforms(SDL_GPUCommandBuffer* commands, const Mat4f& projection, Vec4f clip = {0, 0, 0, 1},
                   bool force_clip = false)
        : _commands(commands) {
        std::memcpy(_uniforms.view_projection, projection.m, sizeof(_uniforms.view_projection));
        std::copy_n(&clip.x, 4, _uniforms.clip);
        _uniforms.first[3] = force_clip ? 1u : 0u;
    }

    u32 bind(u32 first, u32 list, bool surface) {
        if (surface) {
            _uniforms.first[0] = first;
            _uniforms.first[1] = list;
            SDL_PushGPUVertexUniformData(_commands, 0, &_uniforms, sizeof(_uniforms));
            _mode = ~0u;
            return 0;
        }
        const u32 mode = list != 0 ? 1u : 0u;
        if (_mode != mode) {
            _uniforms.first[0] = 0;
            _uniforms.first[1] = mode;
            SDL_PushGPUVertexUniformData(_commands, 0, &_uniforms, sizeof(_uniforms));
            _mode = mode;
        }
        return list != 0 ? list - 1 : first;
    }

    DrawUniforms& indirect() {
        _mode = ~0u; // the indirect recorder writes and pushes its own block
        return _uniforms;
    }

private:
    SDL_GPUCommandBuffer* _commands;
    DrawUniforms _uniforms{};
    u32 _mode = ~0u;
};

} // namespace

Result3D<SunShadow3D> GpuRenderer3D::render_sun_shadow(const Texture& target, IPreparedSceneBackend3D& input,
                                                       Vec2i receiver, RenderDebugStats3D& stats) {
    const auto fail = [] {
        return Result3D<SunShadow3D>{std::nullopt, {"incompatible/expired shadow inputs or GPU recording failed"}};
    };
    auto* prepared = dynamic_cast<GpuPreparedScene3D*>(&input);
    const auto* depth = dynamic_cast<const GpuTextureBackend*>(target.backend().get());
    constexpr auto usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    if (!_capabilities.sun_shadow_pass || !prepared || prepared->owner != this || !prepared->valid() || !depth ||
        !depth->texture() || !depth->texture().belongs_to(_device->handle()) ||
        depth->texture().format() != SDL_GPU_TEXTUREFORMAT_D32_FLOAT || (depth->texture().usage() & usage) != usage ||
        !target.array_layers() || target.array_layers() > max_shadow_cascades || target.size().x != target.size().y ||
        receiver.x <= 0 || receiver.y <= 0)
        return fail();
    const auto waits = _device->idle_waits();
    const auto pipelines = _owner->_pipelines.size();
    collect_mesh_buffers();
    if (!preparation_live(prepared->frame))
        return fail();
    GpuView3D scratch;
    scratch._size = receiver;
    FrameCtx ctx{&scratch, *prepared->sources[0].scene, stats};
    ctx.prepared = prepared;
    ctx.geometry_only = true;
    ctx.public_shadow = true;
    ctx.sun_depth = &depth->texture();
    ctx.sun_size = static_cast<u32>(target.size().x);
    ctx.sun_layers = target.array_layers();
    _local_views.clear();
    _particle_batches.clear();
    setup_frame(ctx);
    fit_sun_shadow(ctx);
    cull_and_upload(ctx);
    order_draws(ctx);
    _owner->ensure_frame();
    _owner->flush_to_frame();
    ctx.commands = _owner->_frame->command_buffer();
    ctx.storage = _instances ? _instances->handle() : nullptr;
    ctx.joints = _joints ? _joints->handle() : nullptr;
    ctx.joint_offsets = _joint_offsets ? _joint_offsets->handle() : nullptr;
    _owner->retain(target);
    cluster_pass_gpu(ctx, 0);
    const bool complete = shadow_pass(ctx);
    resume_2d();
    stats.pipelines_made = static_cast<u32>(_owner->_pipelines.size() - pipelines);
    stats.device_waits = static_cast<u32>(_device->idle_waits() - waits);
    if (!complete)
        return fail();
    depth->bump_version();
    SunShadow3D result{target, ctx.plan};
    result.projection.count = ctx.cascades;
    if (ctx.cascades == 1) {
        result.projection.cascade[0].view_projection = ctx.light_vp;
        result.projection.cascade[0].texel_world = ctx.texel_world;
        result.projection.cascade[0].depth_range = ctx.depth_range;
    }
    return {std::move(result), {}};
}

Result3D<LocalShadows3D> GpuRenderer3D::render_local_shadows(const Texture& target, IPreparedSceneBackend3D& input,
                                                             std::span<const LocalShadowRequest3D> requests,
                                                             Vec2i receiver, RenderDebugStats3D& stats) {
    const auto fail = [](const char* reason) { return Result3D<LocalShadows3D>{std::nullopt, {reason}}; };
    auto* prepared = dynamic_cast<GpuPreparedScene3D*>(&input);
    const auto* depth = dynamic_cast<const GpuTextureBackend*>(target.backend().get());
    constexpr auto usage = SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    if (!_capabilities.local_shadow_pass || !prepared || prepared->owner != this || !prepared->valid() || !depth ||
        !depth->texture() || !depth->texture().belongs_to(_device->handle()) ||
        depth->texture().format() != SDL_GPU_TEXTUREFORMAT_D32_FLOAT || (depth->texture().usage() & usage) != usage ||
        !target.array_layers() || target.array_layers() > max_local_shadow_layers ||
        target.size().x != target.size().y || receiver.x <= 0 || receiver.y <= 0 ||
        requests.size() > max_spot_shadow_maps + max_point_shadow_maps)
        return fail("incompatible or expired local shadow inputs");
    const auto& scene = *prepared->sources[0].scene;
    LocalShadows3D result{target, {}};
    result.maps.reserve(requests.size());
    const auto finite = [](Vec3f v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
    for (const auto& request : requests) {
        const bool spot = request.kind == LocalShadowKind3D::Spot;
        if ((!spot && request.kind != LocalShadowKind3D::Point) ||
            request.light >= (spot ? scene.lights.spots.size() : scene.lights.points.size()))
            return fail("invalid local shadow light index or kind");
        LocalShadowMap3D map;
        map.source = request;
        if (!map.source.resolution)
            map.source.resolution = static_cast<u32>(target.size().x);
        if (map.source.resolution > static_cast<u32>(target.size().x))
            return fail("local shadow viewport exceeds array extent");
        const auto fit = [&](const auto& light) {
            if (!finite(light.position) || !std::isfinite(light.radius) || light.radius <= 0 ||
                !std::isfinite(light.shadow_bias) || !std::isfinite(light.shadow_normal_offset) ||
                !std::isfinite(light.shadow_softness) || !std::isfinite(light.shadow_distance) ||
                !std::isfinite(light.shadow_near_plane))
                return false;
            map.bias = std::max(light.shadow_bias, 0.f);
            map.normal_offset = std::max(light.shadow_normal_offset, 0.f);
            map.softness = std::clamp(light.shadow_softness, .25f, 4.f);
            map.fade_distance = local_shadow_far(light.shadow_distance, light.radius);
            return true;
        };
        if (spot) {
            const auto& light = scene.lights.spots[request.light];
            if (!fit(light) || !finite(light.direction) || length_squared(light.direction) == 0 ||
                !std::isfinite(light.inner_angle) || !std::isfinite(light.outer_angle))
                return fail("invalid spot light shadow settings");
            map.projection[0] = spot_shadow_view(light, map.source.resolution);
        } else {
            const auto& light = scene.lights.points[request.light];
            if (!fit(light))
                return fail("invalid point light shadow settings");
            for (u32 face = 0; face < cube_faces; ++face)
                map.projection[face] = cube_face_view(light, face, map.source.resolution);
        }
        result.maps.push_back(map);
    }
    if (!valid_local_maps(result, scene))
        return fail("invalid local shadow layer layout or fitted projection");
    const auto waits = _device->idle_waits();
    const auto pipelines = _owner->_pipelines.size();
    collect_mesh_buffers();
    if (!preparation_live(prepared->frame))
        return fail("prepared frame expired during mesh collection");
    GpuView3D scratch;
    scratch._size = receiver;
    FrameCtx ctx{&scratch, scene, stats};
    ctx.prepared = prepared;
    ctx.geometry_only = true;
    ctx.public_local = true;
    _particle_batches.clear();
    _local_views.clear();
    setup_frame(ctx);
    static constexpr Vec3f axes[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    u64 used = 0;
    for (const auto& map : result.maps) {
        const bool spot = map.source.kind == LocalShadowKind3D::Spot;
        Vec3f centre, eye, axis{};
        f32 radius;
        if (spot) {
            const auto& light = scene.lights.spots[map.source.light];
            spot_bounding_sphere(light, centre, radius);
            eye = light.position;
            axis = spot_cone(light).axis;
        } else {
            const auto& light = scene.lights.points[map.source.light];
            centre = eye = light.position;
            radius = light.radius;
        }
        for (u32 face = 0; face < (spot ? 1u : cube_faces); ++face) {
            const auto& projection = map.projection[face];
            LocalView view;
            view.view_projection = projection.view_projection;
            view.frustum = frustum_of(projection.view_projection);
            view.texture = depth->texture().handle();
            view.layer = map.source.first_layer + face;
            view.size = map.source.resolution;
            view.eye = eye;
            view.axis = spot ? axis : axes[face];
            view.near_plane = projection.near_plane;
            view.per_unit = .5f * static_cast<f32>(view.size) / std::max(projection.tan_half, 1e-3f);
            view.kind = spot ? 0 : 1;
            view.owner = map.source.light;
            view.centre = centre;
            view.radius = radius;
            view.bounded = true;
            used |= u64{1} << view.layer;
            _local_views.push_back(view);
        }
    }
    cull_and_upload(ctx);
    build_local_shadows(ctx);
    _owner->ensure_frame();
    _owner->flush_to_frame();
    ctx.commands = _owner->_frame->command_buffer();
    ctx.joints = _joints ? _joints->handle() : nullptr;
    ctx.joint_offsets = _joint_offsets ? _joint_offsets->handle() : nullptr;
    _owner->retain(target);
    bool complete = local_shadow_pass(ctx);
    for (u32 layer = 0; layer < target.array_layers(); ++layer)
        if (!(used & (u64{1} << layer))) {
            const auto clear = depth_target(depth->texture().handle(), SDL_GPU_STOREOP_STORE, false, layer);
            if (auto* pass = SDL_BeginGPURenderPass(ctx.commands, nullptr, 0, &clear))
                SDL_EndGPURenderPass(pass);
            else
                complete = false;
        }
    resume_2d();
    stats.local_shadow_bytes = u64(target.size().x) * target.size().y * target.array_layers() * 4;
    stats.pipelines_made = static_cast<u32>(_owner->_pipelines.size() - pipelines);
    stats.device_waits = static_cast<u32>(_device->idle_waits() - waits);
    if (!complete)
        return fail("GPU local shadow recording failed");
    depth->bump_version();
    return {std::move(result), {}};
}

bool GpuRenderer3D::local_shadow_pass(FrameCtx& ctx) {
    RenderDebugStats3D& stats = ctx.stats;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    const auto finish = [&](bool ok) {
        if (!ctx.public_local && !ctx.portal_shadow_pass) {
            stats.local_shadow_static_bytes =
                _local_static_map ? u64(_local_side) * _local_side * _local_layers * 4 : 0;
            stats.local_shadow_bytes += stats.local_shadow_static_bytes;
        }
        return ok;
    };
    // Cached or camera-culled maps need no caster buffers, even on first use.
    if (std::none_of(_local_views.begin(), _local_views.end(), [](const LocalView& view) { return view.drawn; }))
        return finish(true);
    if (!_local_lists)
        return finish(false);
    bool complete = true;
    SDL_GPUBuffer* instances = _local_instances ? _local_instances->handle() : nullptr;
    SDL_GPUBuffer* lists = _local_lists ? _local_lists->handle() : instances;
    SDL_GPUBuffer* joint_offsets = _local_joint_offsets ? _local_joint_offsets->handle() : nullptr;
    // Stock variants, including the optional position-only vertex stream. Avoid
    // rebuilding/searching the full pipeline key for every caster in every map.
    std::array<SDL_GPUGraphicsPipeline*, 16> pipelines{};
    const auto stock_pipeline = [&](bool cull, bool cutout, bool skinned, bool& compact) {
        const auto get = [&] {
            const u32 variant = u32(cull) | (u32(cutout) << 1) | (u32(skinned) << 2) | (u32(compact) << 3);
            SDL_GPUGraphicsPipeline*& p = pipelines[variant];
            if (!p)
                p = pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, cull, Pass::Shadow, cutout, nullptr, false, skinned,
                             false, false, Unlit::Off, false, nullptr, compact);
            return p;
        };
        SDL_GPUGraphicsPipeline* p = get();
        if (!p && compact) {
            compact = false;
            p = get(); // Optional pipeline allocation can fall back to the original vertex stream.
        }
        return p;
    };
    // Resolve ordinary depth-state groups once for all drawn maps of this call.
    // Keep small/single-map passes on the existing loop: they cannot amortize
    // this source table. No pointer survives the next recording call.
    const bool shared =
        _local_entries.size() >= 128 &&
        std::count_if(_local_views.begin(), _local_views.end(), [](const LocalView& view) { return view.drawn; }) >= 2;
    _local_records.clear();
    if (shared) {
        _local_record_refs.assign(_refs.size(), ~0u);
        _local_records.reserve(std::min(_refs.size(), _local_entries.size()));
    }
    // 0: original complete map; 1: bake unchanged opaque geometry; 2: live remainder.
    const auto record = [&](SDL_GPURenderPass* pass, const LocalView& view, u32 subset) {
        bool recorded = true;
        ShadowUniforms uniforms{commands, view.view_projection, view.clip, ctx.portal_shadow_pass};
        DrawBinder binder{pass};
        for (u32 e = view.entry_first; e < view.entry_first + view.entry_count; ++e) {
            const LocalEntry& entry = _local_entries[e];
            const bool fixed = subset != 0 && _local_static_refs[entry.ref];
            if (subset == 1 && !fixed)
                continue;
            if (subset == 2 && fixed)
                continue;
            if (shared && !entry.clustered && entry.level == 0) {
                // The selection compiler already proves this group's mesh,
                // instance table and stock depth state identical. Its source
                // representative can differ between maps and locality windows.
                const u32 group = _local_batch_refs[entry.ref];
                u32& record = _local_record_refs[group];
                if (record == ~0u) {
                    const DrawRef& ref = _refs[group];
                    const Material3D& material = ref.draw->material;
                    if (ref.skinned || ref.clustered || ref.levels != 1 || material.blend == Blend3D::Mask ||
                        (material.surface.backend() && pass_surface(material))) {
                        record = ~1u;
                    } else {
                        bool compact = ref.mesh->has_shadow_mesh();
                        SDL_GPUGraphicsPipeline* p = stock_pipeline(!material.double_sided, false, false, compact);
                        if (!p) {
                            // Preserve per-entry allocation retries and incomplete-map handling.
                            recorded = false;
                            continue;
                        }
                        const auto& level = ref.mesh->levels.front();
                        record = static_cast<u32>(_local_records.size());
                        _local_records.push_back(
                            {p, ref.retained != ~0u ? _retained[ref.retained].buffer->handle() : instances, ref.mesh,
                             level.index_count, level.first_index, compact});
                    }
                }
                if (record != ~1u) {
                    const LocalRecord& source = _local_records[record];
                    binder.bind_shadow(source.pipeline, source.instances, lists, source.mesh, source.compact);
                    const u32 first = uniforms.bind(0, entry.list_first + 1, false);
                    binder.draw(source.index_count, entry.count, source.first_index, first);
                    ++stats.local_shadow_draws;
                    stats.local_shadow_casters += entry.count;
                    stats.local_shadow_triangles += static_cast<u64>(source.index_count / 3) * entry.count;
                    continue;
                }
            }
            const DrawRef& ref = _refs[entry.ref];
            const Material3D& caster = ref.draw->material;
            const bool cutout = caster.blend == Blend3D::Mask;
            if (ref.skinned && (!ctx.joints || !joint_offsets)) {
                recorded = false;
                continue;
            }
            // (A surface's own cut-out, or its vertices moved, is its pipeline, not one of the pass's few.)
            const GpuSurfaceShader3D* own = caster.surface.backend() ? pass_surface(caster) : nullptr;
            SDL_GPUGraphicsPipeline* surfaced =
                own ? pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, !caster.double_sided, Pass::Shadow, cutout, nullptr,
                               false, ref.skinned, false, false, Unlit::Off, false, own)
                    : nullptr;
            bool compact = !own && !cutout && !ref.skinned && !entry.clustered && ref.mesh->has_shadow_mesh();
            SDL_GPUGraphicsPipeline* p =
                own ? surfaced : stock_pipeline(!caster.double_sided, cutout, ref.skinned, compact);
            if (!p) {
                recorded = false;
                continue;
            }
            SDL_GPUBuffer* const plain[2] = {ref.retained != ~0u ? _retained[ref.retained].buffer->handle() : instances,
                                             lists};
            SDL_GPUBuffer* const posed[4] = {instances, lists, ctx.joints, joint_offsets};
            binder.bind_pipeline(p, ref.skinned ? posed : plain, ref.skinned ? 4 : 2);
            // A clustered mesh's copies are drawn from the cut the light's map made of each (a run of the compacted
            // indices); else the mesh whole.
            if (entry.clustered && !_local_index_buffer) {
                recorded = false;
                continue;
            }
            binder.bind_mesh(ref.mesh, entry.clustered ? _local_index_buffer->handle() : nullptr, compact);
            if (ref.skinned) {
                binder.bind_skin(ref.mesh);
            }
            if (cutout) {
                bind_cutout(commands, pass, caster);
            }
            if (own && own->offsets() && !ref.skinned)
                bind_offset(commands, pass, caster, false);
            if (entry.clustered) {
                for (u32 n = 0; n < entry.count; ++n) {
                    const std::array<u32, 2>& run = _local_runs[entry.run_first + n];
                    const u32 first = uniforms.bind(_local_list[entry.list_first + n], 0, own != nullptr);
                    binder.draw(run[1], 1, run[0], first);
                    ++stats.local_shadow_draws;
                    ++stats.local_shadow_casters;
                    stats.local_shadow_triangles += run[1] / 3;
                }
                continue;
            }
            const GpuMesh3D::Level& level =
                ref.mesh->levels[std::min<std::size_t>(entry.level, ref.mesh->levels.size() - 1)];
            const u32 first = uniforms.bind(0, entry.list_first + 1, own != nullptr);
            binder.draw(level.index_count, entry.count, level.first_index, first);
            ++stats.local_shadow_draws;
            stats.local_shadow_casters += entry.count;
            stats.local_shadow_triangles += static_cast<u64>(level.index_count / 3) * entry.count;
        }
        return recorded;
    };
    SDL_GPUGraphicsPipeline* restore = nullptr;
    if (_local_static_map && std::any_of(_local_views.begin(), _local_views.end(),
                                         [](const LocalView& view) { return view.static_cached || view.static_build; }))
        restore = shadow_restore_pipeline();
    for (LocalView& view : _local_views) {
        if (!view.drawn)
            continue;
        SDL_GPUGraphicsPipeline* clear = nullptr;
        if (view.packed) {
            clear = _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                          .fragment = _shadow_shader.handle(),
                                                          .layout = GpuVertexLayout::None,
                                                          .depth_stencil = _shadow_format,
                                                          .depth = GpuDepthTest::Overwrite,
                                                          .depth_only = true});
            if (!clear) {
                _local_cache[view.cache].valid = false;
                complete = false;
                continue;
            }
        }
        const auto begin = [&](SDL_GPUTexture* texture, bool restored) {
            auto depth = depth_target(texture, SDL_GPU_STOREOP_STORE, false, view.layer);
            if (view.packed || restored || view.append_depth)
                depth.load_op = SDL_GPU_LOADOP_LOAD;
            SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(commands, nullptr, 0, &depth);
            if (!pass)
                return pass;
            const SDL_GPUViewport square{f32(view.x), f32(view.y), f32(view.size), f32(view.size), 0.0f, 1.0f};
            const SDL_Rect scissor{int(view.x), int(view.y), int(view.size), int(view.size)};
            SDL_SetGPUViewport(pass, &square);
            SDL_SetGPUScissor(pass, &scissor);
            if (view.packed && !restored && !view.append_depth) {
                SDL_BindGPUGraphicsPipeline(pass, clear);
                SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
            }
            return pass;
        };
        bool static_ready = restore && view.static_cached && _local_static_cache[view.cache].valid;
        if (restore && view.static_build) {
            // Invalidate old owners of this region, including maps not wanted
            // now: atlas repacking must never revive an overwritten image.
            for (auto& cache : _local_static_cache)
                if (cache.valid && cache.layer == view.layer && cache.x < view.x + view.size &&
                    view.x < cache.x + cache.size && cache.y < view.y + view.size && view.y < cache.y + cache.size)
                    cache.valid = false;
            if (auto* pass = begin(_local_static_map.handle(), false)) {
                const u32 draws = stats.local_shadow_draws, casters = stats.local_shadow_casters;
                const u64 triangles = stats.local_shadow_triangles;
                static_ready = record(pass, view, 1);
                SDL_EndGPURenderPass(pass);
                LocalStaticCache& cache = _local_static_cache[view.cache];
                cache.valid = static_ready;
                cache.draws = stats.local_shadow_draws - draws;
                cache.casters = stats.local_shadow_casters - casters;
                cache.triangles = stats.local_shadow_triangles - triangles;
                if (static_ready)
                    ++stats.local_shadow_static_builds;
            }
        }
        SDL_GPURenderPass* pass = begin(view.texture, static_ready);
        if (!pass) {
            if (!ctx.public_local)
                _local_cache[view.cache].valid = false;
            complete = false;
            continue;
        }
        if (static_ready) {
            SDL_BindGPUGraphicsPipeline(pass, restore);
            const SDL_GPUTextureSamplerBinding source{_local_static_map.handle(), _owner->_sampler_nearest};
            SDL_BindGPUFragmentSamplers(pass, 0, &source, 1);
            const std::array<i32, 4> layer{static_cast<i32>(view.layer), 0, 0, 0};
            SDL_PushGPUFragmentUniformData(commands, 0, layer.data(), sizeof(layer));
            SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
            if (view.static_cached) {
                const LocalStaticCache& cache = _local_static_cache[view.cache];
                ++stats.local_shadow_static_cached;
                stats.local_shadow_static_skipped_draws += cache.draws;
                stats.local_shadow_static_skipped_casters += cache.casters;
                stats.local_shadow_static_skipped_triangles += cache.triangles;
            }
        }
        // (A view without its unchanged copies listed is whole only over their saved depth.)
        complete = record(pass, view, static_ready ? 2u : 0u) && (static_ready || !view.static_skipped) && complete;
        if (ctx.portal_shadow_pass) {
            auto* boundary = _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                                   .fragment = _portal_shadow_shader.handle(),
                                                                   .layout = GpuVertexLayout::None,
                                                                   .depth_stencil = _shadow_format,
                                                                   .depth = GpuDepthTest::TestWrite,
                                                                   .depth_only = true});
            if (boundary) {
                struct {
                    Mat4f to_world;
                    Vec4f clip, info;
                    std::array<PortalSunLight, max_portal_sun_maps> portal;
                } u{view.view_projection.inverse(),
                    view.clip,
                    {f32(ctx.portal_sun.count), f32(view.size), f32(view.x), f32(view.y)},
                    ctx.portal_sun.lights};
                SDL_BindGPUGraphicsPipeline(pass, boundary);
                SDL_PushGPUFragmentUniformData(commands, 0, &u, sizeof(u));
                SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
            } else {
                complete = false;
            }
        }
        if (!ctx.public_local && !draw_particle_shadows(ctx, pass, view.view_projection, true, 0, view.clip)) {
            _local_cache[view.cache].valid = false;
            complete = false;
        }
        if (!complete && !ctx.public_local)
            _local_cache[view.cache].valid = false;
        SDL_EndGPURenderPass(pass);
    }
    return finish(complete);
}

bool GpuRenderer3D::portal_shadow_pass(FrameCtx& ctx) {
    if (ctx.portal_lamp_views.empty() && (!ctx.shadows || !ctx.portal_sun.shadow_count))
        return true;
    auto original = std::move(_local_views);
    _local_views = std::move(ctx.portal_lamp_views);
    for (u32 i = 0; i < ctx.portal_sun.count + ctx.portal_sun.chains; ++i) {
        const auto& light = ctx.portal_sun.lights[i];
        if (light.aperture[3] < 0)
            continue;
        Mat4f receiver;
        std::memcpy(receiver.m, light.shadow_matrix, sizeof(receiver.m));
        // The extra beams borrow the second opening's two phases and need only the near phase.
        const u32 phases = i < ctx.portal_sun.count ? 2 : 1;
        for (u32 source = 0; source < phases; ++source) {
            LocalView view;
            view.view_projection = source ? ctx.portal_sun.source_projection[i] : receiver;
            view.frustum = frustum_of(view.view_projection);
            view.texture = ctx.sun_depth->handle();
            view.layer = u32(light.aperture[3]);
            view.cache = gi_sun_cache + 1 + 2 * i + source;
            view.size = ctx.sun_size;
            view.portal_sun = true;
            view.append_depth = source != 0;
            view.clip = source ? ctx.portal_sun.source_clip[i]
                               : Vec4f{light.plane[0], light.plane[1], light.plane[2], light.plane[3]};
            view.clip.w -= 0.005f;
            view.axis = source ? -normalize(ctx.scene.lights.sun.direction)
                               : Vec3f{-light.direction[0], -light.direction[1], -light.direction[2]};
            view.per_unit = 1.0f / std::max(ctx.portal_sun.texel_world[i], 1e-6f);
            view.kind = 2;
            _local_views.push_back(view);
        }
    }
    if (_local_views.empty()) {
        _local_views = std::move(original);
        return true;
    }
    ctx.portal_shadow_pass = true;
#ifndef KIN_OMIT_GPU_PARTICLES
    if (!_particle_cast_batches.empty())
        for (const auto& view : _local_views)
            build_particle_cast_view(ctx, view.view_projection, false);
#endif
    const u32 maps = ctx.stats.local_shadow_maps, drawn = ctx.stats.local_shadow_drawn;
    build_local_shadows(ctx);
    ctx.stats.local_shadow_maps += maps;
    ctx.stats.local_shadow_drawn += drawn;
    for (u32 i = 0; i < _local_views.size();) {
        const bool pair = i + 1 < _local_views.size() && _local_views[i + 1].append_depth;
        const u32 phases = pair ? 2 : 1;
        if (_local_views[i].cached && (!pair || _local_views[i + 1].cached)) {
            for (u32 j = 0; j < phases; ++j)
                _local_views[i + j].drawn = false;
            ctx.stats.local_shadow_drawn -= phases;
            ctx.stats.local_shadow_cached += phases;
        }
        i += phases;
    }
    upload_particle_casts(ctx);
    _owner->flush_to_frame();
    ctx.commands = _owner->_frame->command_buffer();
    ctx.joints = _joints ? _joints->handle() : nullptr;
    const bool ok = local_shadow_pass(ctx);
    _local_views = std::move(original);
    ctx.portal_shadow_pass = false;
    return ok;
}

bool GpuRenderer3D::shadow_pass(FrameCtx& ctx) {
    KIN_PROFILE_SCOPE("render3d.sun_shadow");
    RenderDebugStats3D& stats = ctx.stats;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    SDL_GPUBuffer* storage = ctx.storage;
    // The shadow maps: casters (seen or casting into view) from the sun, a
    // pass to each cascade's layer.
    stats.shadow_cascades = ctx.shadows ? ctx.cascades : 0;
    if (ctx.sun_shadow_cached) {
        stats.shadow_cached = true; // the maps hold what this render would draw into them
        return true;
    }
    bool complete = ctx.shadows;
    SDL_GPUBuffer* shadow_storage[2] = {storage, _caster_lists && ctx.cascades > 1 ? _caster_lists->handle() : storage};
    SDL_GPUBuffer* cluster_index = cluster_index_buffer();
    std::array<SDL_GPUGraphicsPipeline*, 16> pipelines{};
    for (u32 k = 0; ctx.shadows && k < ctx.cascades; ++k) {
        // Not cycled: the frames before are done with it in queue order, and
        // a frame rendering several views would otherwise be handed a new
        // map for each (64 MB at 4096: 7 ms a render, measured, instead of 2).
        if (!ctx.public_shadow) // (a portal's sun map kept in this layer, by a scene with fewer cascades)
            overwrite_local(LocalCache::Array::Sun, k, 0, 0, ctx.sun_size, nullptr);
        const SDL_GPUDepthStencilTargetInfo depth =
            depth_target(ctx.sun_depth->handle(), SDL_GPU_STOREOP_STORE, /*cycle=*/false, k);
        SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(commands, nullptr, 0, &depth);
        complete = complete && pass != nullptr;
        if (pass) {
            set_viewport(pass, ctx.sun_size, ctx.sun_size);
            ShadowUniforms uniforms{commands, ctx.cascades > 1 ? ctx.plan.cascade[k].view_projection : ctx.light_vp};
            DrawBinder binder{pass};
            // Casters one after another with the same pipeline, table and mesh whose copies follow on in the list (a
            // scene of many single copies): one draw for the run, recorded when it ends.
            struct Run {
                SDL_GPUGraphicsPipeline* pipeline = nullptr;
                u32 retained = ~0u;
                const GpuMesh3D* mesh = nullptr;
                bool listed = false;
                u32 first = 0, count = 0;
            } run;
            const auto flush = [&] {
                if (run.count == 0)
                    return;
                binder.draw(run.mesh->levels[0].index_count, run.count, run.mesh->levels[0].first_index, run.first);
                ++stats.shadow_draws;
                run.count = 0;
            };
            for (const DrawRef& ref : _refs) {
                const u32 total = ctx.cascades > 1 ? ref.cascade_count[k] : ref.out_count() + ref.out_extra();
                if (!ref.caster || total == 0) {
                    continue;
                }
                // (The material is read only for a cut-out's picture or a surface shader's pipeline: sun_kind has the
                // rest.)
                const Material3D& caster = ref.draw->material;
                const u8 kind = ref.live ? sun_kind_of(*ref.draw, ref.skinned) : ref.sun_kind;
                const bool cutout = (kind & 2) != 0, one_sided = (kind & 1) != 0;
                if (ref.skinned && (!storage || !ctx.joints || !ctx.joint_offsets)) {
                    continue;
                }
                const GpuSurfaceShader3D* own = (kind & 16) ? pass_surface(caster) : nullptr;
                const Pass stock = (kind & 8) ? Pass::UnclippedSunShadow : Pass::Shadow;
                const u32 variant = kind & 15u;
                SDL_GPUGraphicsPipeline*& cached = pipelines[variant];
                if (!own && !cached)
                    cached = pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, one_sided, stock, cutout, nullptr, false,
                                      ref.skinned);
                SDL_GPUGraphicsPipeline* p =
                    own ? pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, one_sided, Pass::Shadow, cutout, nullptr, false,
                                   ref.skinned, false, false, Unlit::Off, false, own)
                        : cached;
                if (!p) {
                    complete = false;
                    continue;
                }
                const bool joinable = !own && !cutout && !ref.skinned && !ref.clustered && ref.levels == 1;
                if (joinable && run.count) {
                    const u32 list = ctx.cascades > 1      ? ref.cascade_level_first[k][0] + 1
                                     : ref.retained != ~0u ? ref.level_first[0] + 1
                                                           : 0;
                    if (run.pipeline == p && run.retained == ref.retained && run.mesh == ref.mesh &&
                        run.listed == (list != 0) &&
                        (list != 0 ? list - 1 : ref.level_first[0]) == run.first + run.count) {
                        run.count += total;
                        stats.shadow_casters += total;
                        stats.cascade_casters[k] += total;
                        continue;
                    }
                }
                flush();
                // A skinned copy's shader also reads the frame's joint matrices and each copy's first.
                SDL_GPUBuffer* const skinned_storage[4] = {storage, shadow_storage[1], ctx.joints, ctx.joint_offsets};
                SDL_GPUBuffer* const retained_storage[2] = {
                    ref.retained != ~0u ? _retained[ref.retained].buffer->handle() : nullptr,
                    ctx.cascades > 1    ? shadow_storage[1]
                    : _retained_indices ? _retained_indices->handle()
                                        : nullptr};
                binder.bind_pipeline(p,
                                     ref.retained != ~0u ? retained_storage
                                     : ref.skinned       ? skinned_storage
                                                         : shadow_storage,
                                     ref.skinned ? 4 : 2);
                if (ref.clustered) {
                    if (!cluster_index)
                        continue;
                    binder.bind_mesh(ref.mesh, cluster_index);
                }
                if (cutout) {
                    bind_cutout(commands, pass, caster);
                }
                if (own && own->offsets() && !ref.skinned)
                    bind_offset(commands, pass, caster, false);
                // A clustered mesh: a draw for each copy, over its run of the frame's compacted indices (this map's).
                if (ref.clustered && _gc.active) {
                    draw_cluster_indirect(ref, commands, pass, uniforms.indirect(), ctx.cascades > 1 ? 1 + k : 1);
                    ++stats.shadow_draws;
                    stats.shadow_casters += total;
                    stats.cascade_casters[k] += total;
                    continue;
                }
                if (ref.clustered) {
                    const u32 view = ctx.cascades > 1 ? 1 + k : 1;
                    for (u32 n = 0; n < total; ++n) {
                        const u32 position = ctx.cascades > 1 ? ref.cascade_level_first[k][0] + n : 0;
                        const u32 slot = ctx.cascades > 1 ? _caster_list[position] : ref.level_first[0] + n;
                        const ClusterRun run = _cluster_runs[slot][view];
                        if (run.count == 0) {
                            continue;
                        }
                        const u32 first = uniforms.bind(ctx.cascades > 1 ? 0 : slot,
                                                        ctx.cascades > 1 ? position + 1 : 0, own != nullptr);
                        binder.draw(run.count, 1, run.first, first);
                        ++stats.shadow_draws;
                        ++stats.shadow_casters;
                        ++stats.cascade_casters[k];
                    }
                    continue;
                }
                // A draw for each level of detail the casters are at (the one level, without).
                for (u32 l = 0; l < ref.levels; ++l) {
                    const u32 count =
                        ctx.cascades > 1 ? ref.cascade_level_count[k][l] : ref.level_seen[l] + ref.level_extra[l];
                    if (count == 0) {
                        continue;
                    }
                    const u32 list = ctx.cascades > 1      ? ref.cascade_level_first[k][l] + 1
                                     : ref.retained != ~0u ? ref.level_first[l] + 1
                                                           : 0;
                    const u32 first = uniforms.bind(ref.level_first[l], list, own != nullptr);
                    binder.bind_mesh(ref.mesh, l == 0 && !own ? ref.mesh->sun_indices.handle() : nullptr);
                    if (ref.skinned)
                        binder.bind_skin(ref.mesh);
                    stats.shadow_casters += count;
                    stats.cascade_casters[k] += count;
                    if (joinable) { // (drawn when the run ends)
                        run = {p, ref.retained, ref.mesh, list != 0, first, count};
                        continue;
                    }
                    binder.draw(ref.mesh->levels[l].index_count, count, ref.mesh->levels[l].first_index, first);
                    ++stats.shadow_draws;
                }
            }
            flush();
            // Public mesh shadows exclude particles, including scratch retained
            // from a preceding stock render of another scene.
            if (!ctx.public_shadow)
                complete = draw_particle_shadows(ctx, pass,
                                                 ctx.cascades > 1 ? ctx.plan.cascade[k].view_projection : ctx.light_vp,
                                                 false, k) &&
                           complete;
            SDL_EndGPURenderPass(pass);
        }
    }
    if (ctx.public_shadow) {
        // Initialize every layer, including unused cascades or an inactive sun.
        for (u32 k = ctx.cascades; k < ctx.sun_layers; ++k) {
            const auto depth = depth_target(ctx.sun_depth->handle(), SDL_GPU_STOREOP_STORE, false, k);
            if (auto* pass = SDL_BeginGPURenderPass(commands, nullptr, 0, &depth))
                SDL_EndGPURenderPass(pass);
            else
                return false;
        }
    } else
        shadow_drawn(ctx, complete);
    return !ctx.shadows || complete;
}

} // namespace kin::gpu
