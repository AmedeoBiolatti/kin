#include "gpu_draw3d.hpp"

#include "gpu_device.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_material3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"
#include "gpu_shader_features.hpp"
#include "gpu_visibility3d.hpp"

#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
#include "gpu_vulkan_timing.hpp"
#endif
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <kin/core/profile.hpp>
#include <map>
#include <optional>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace kin::gpu {

namespace {

// A custom material shader's: kin_param(0..3).
struct CustomUniforms {
    f32 values[16];
};
static_assert(sizeof(CustomUniforms) == 64);

// prepass_velocity.vert's and mesh_velocity.vert's, a draw. DrawUniforms is its first 96 bytes, so that a pipeline with
// mesh.vert (a custom shader's) can be given the same block in the main pass.
struct VelocityUniforms {
    f32 view_projection[16];                // jittered: where the pixel is drawn
    u32 first[4];                           // x: the draw's first instance
    f32 clip[4] = {0.0f, 0.0f, 0.0f, 1.0f}; // Camera3D::clip_plane
    f32 current[16];                        // this frame's, without the jitter
    f32 prior[16];                          // the last frame's
};
static_assert(sizeof(VelocityUniforms) == 224);

// mesh_fog.frag's slot 2.
struct FogBlockUniforms {
    FogParamUniforms fog;
    AtmosphereUniforms sky;
    f32 table[sky_model::FogTable3D::rows * 16]; // the sky's light for colour_from_sky (sky_model::FogTable3D's rows)
};
static_assert(sizeof(FogBlockUniforms) == 144 + 3072);
static_assert(sizeof(FogBlockUniforms) <= 4096, "SDL_GPU binds 4 KiB of a pushed uniform block");
// The legacy custom parameter prefix remains at slot 2. Fog follows it;
// local-light data stays in slot 3, keeping every pushed block below 4 KiB.
struct CustomFogUniforms {
    CustomUniforms custom;
    FogBlockUniforms fog;
};
static_assert(sizeof(CustomFogUniforms) == 3280 && sizeof(CustomFogUniforms) <= 4096);

// A scattering material's fields of its block (kin_material_uniforms.inc.glsl's subsurface, subsurface_radius): its
// share, its profile's number in `table`, its fallback thickness, whether light goes through it; its radius.
void subsurface_uniforms(std::array<LinearRgb, 16>& table, u32& count, const Material3D& m, f32* sss, f32* radius) {
    sss[0] = std::clamp(m.subsurface, 0.0f, 1.0f);
    // (Its light's mask is this plus one; negative, the same of a material that receives no decals.)
    const f32 profile = static_cast<f32>(subsurface_profile(table, count, m.subsurface_radius));
    sss[1] = m.receives_decals ? profile : -profile - 2.0f;
    sss[2] = std::max(m.subsurface_thickness, 0.0f);
    sss[3] = m.subsurface_transmission ? 1.0f : 0.0f;
    put_color(radius, m.subsurface_radius, 0.0f);
}

} // namespace

u64 GpuRenderer3D::draw_plan_bytes() const {
    return _draw_commands.capacity() * sizeof(DrawCommand) + _draw_bindings.capacity() * sizeof(DrawBindingKey) +
           _draw_order.capacity() * sizeof(u32) + _draw_spans.capacity() * sizeof(DrawSpan) +
           _main_draw_list.capacity() * sizeof(u32);
}

bool GpuRenderer3D::prepare_draw_plan(FrameCtx& ctx) {
    const u32 budget = ctx.scene.debug.cache_draw_commands && _refused_draws.empty()
                           ? std::min<u32>(ctx.scene.debug.draw_command_budget, 4 * 1024 * 1024)
                           : 0;
    const auto clear = [&] {
        _draw_plan_valid = false;
        std::vector<DrawCommand>().swap(_draw_commands);
        std::vector<DrawBindingKey>().swap(_draw_bindings);
        std::vector<u32>().swap(_draw_order);
        std::vector<DrawSpan>().swap(_draw_spans);
        std::vector<u32>().swap(_main_draw_list);
        _main_draw_indices.reset();
        _draw_plans_parked = {};
    };
    if (!budget || _refs.size() * (sizeof(DrawCommand) + sizeof(DrawBindingKey) + sizeof(u32)) > budget) {
        clear();
        return false;
    }
    if (draw_plan_bytes() > budget)
        clear();
    std::array<PreparedKey, 2> keys{};
    for (u32 s = 0; s < ctx.scenes.size(); ++s)
        if (const auto* scene = ctx.scenes[s])
            keys[s] = {scene,
                       scene->draws().data(),
                       scene->instances().data(),
                       scene->draws().size(),
                       scene->draw_identity(),
                       scene->draw_layout_revision()};
    if (keys != _draw_plan_keys) {
        // Another scene's (two scenes drawn in a frame): the plan kept for it, in the place of this one's, which waits
        // its turn.
        const auto same_scenes = [&](const std::array<PreparedKey, 2>& other) {
            return other[0].identity == keys[0].identity && other[1].identity == keys[1].identity;
        };
        if (!same_scenes(_draw_plan_keys)) {
            auto parked =
                std::ranges::find_if(_draw_plans_parked, [&](const ParkedPlan& p) { return same_scenes(p.keys); });
            if (parked == _draw_plans_parked.end())
                parked = std::ranges::min_element(_draw_plans_parked, {}, &ParkedPlan::used);
            std::swap(parked->keys, _draw_plan_keys);
            std::swap(parked->valid, _draw_plan_valid);
            std::swap(parked->commands, _draw_commands);
            std::swap(parked->bindings, _draw_bindings);
            std::swap(parked->order, _draw_order);
            std::swap(parked->spans, _draw_spans);
            parked->used = ++_draw_plan_use;
        }
    }
    if (keys != _draw_plan_keys) {
        // Rebuilt immediate-mode scenes must not pay packet interning/sorting
        // every frame. Observe an unchanged command revision before admission.
        const bool rebuilt = keys[0].identity == _draw_plan_keys[0].identity;
        _draw_plan_keys = keys;
        _draw_plan_valid = false;
        ctx.stats.draw_plan_bytes = draw_plan_bytes();
        return rebuilt;
    }
    if (_draw_plan_valid && keys == _draw_plan_keys && _draw_commands.size() == _refs.size()) {
        ++ctx.stats.draw_plan_hits;
    } else {
        _draw_commands.assign(_refs.size(), {});
        _draw_bindings.clear();
        _draw_order.resize(_refs.size());
        struct Hash {
            std::size_t operator()(const DrawBindingKey& key) const {
                u64 h = u32(key.u) | (u64(key.v) << 8);
                // (Six textures, the graph maps last, but five samplers: each array by its own length.)
                for (const ITextureBackend* texture : key.textures)
                    h = (h ^ reinterpret_cast<std::uintptr_t>(texture)) * 0x9e3779b97f4a7c15ull;
                for (const auto& sampler : key.sampling)
                    h = (h ^ sampler_identity(sampler)) * 0x9e3779b97f4a7c15ull;
                return static_cast<std::size_t>(h ^ (h >> 32));
            }
        };
        std::unordered_map<DrawBindingKey, u32, Hash> bindings;
        for (u32 r = 0; r < _refs.size(); ++r) {
            const auto& material = _refs[r].draw->material;
            const DrawBindingKey binding{{material.texture.backend().get(), material.metallic_roughness.backend().get(),
                                          material.normal.backend().get(), material.occlusion.backend().get(),
                                          material.emissive_texture.backend().get(),
                                          material.graph_maps.backend().get()},
                                         material.wrap_u,
                                         material.wrap_v,
                                         material.texture_samplers};
            const auto [it, added] = bindings.try_emplace(binding, static_cast<u32>(_draw_bindings.size()));
            if (added)
                _draw_bindings.push_back(binding);
            _draw_commands[r].binding = it->second;
            _draw_order[r] = r;
        }
        // Sorting the complete source once and filtering its visible subset is
        // exactly the old stable sort of visible refs: the comparator is static.
        std::stable_sort(_draw_order.begin(), _draw_order.end(), [&](u32 a, u32 b) {
            const auto group = [&](u32 r) {
                const auto& ref = _refs[r];
                const auto pass = pass_of(ref.draw->material);
                return (u64(ref.scene) << 32) | (u64(pass) << 1) |
                       u64(pass != Pass::Alpha && ref.draw->material.double_sided);
            };
            const u64 ag = group(a), bg = group(b);
            return ag != bg ? ag < bg : _refs[a].mesh->serial < _refs[b].mesh->serial;
        });
        _draw_spans.clear();
        for (u32 i = 0; i < _draw_order.size(); ++i) {
            const u32 r = _draw_order[i];
            const auto& ref = _refs[r];
            const auto& m = ref.draw->material;
            if (m.blend == Blend3D::Alpha || m.blend == Blend3D::Additive)
                continue;
            const bool materials =
                !m.unlit && !m.wireframe && !m.shader.backend() && !ref.skinned && !ref.draw->material_live();
            if (!_draw_spans.empty()) {
                auto& span = _draw_spans.back();
                const u32 before = _draw_order[span.first];
                const auto& prior = _refs[before];
                const auto& pm = prior.draw->material;
                // Scalar material values, including mask cutoffs, come from
                // source rows. A material-table pipeline depends only on these
                // structural fields; its actual allocation is checked live.
                if (span.first + span.count == i && span.scene == ref.scene && span.pass == pass_of(m) &&
                    span.decals == m.receives_decals && span.materials == materials &&
                    (!materials ||
                     (prior.mesh == ref.mesh && _draw_commands[before].binding == _draw_commands[r].binding &&
                      pm.double_sided == m.double_sided && pm.surface.backend() == m.surface.backend()))) {
                    ++span.count;
                    continue;
                }
            }
            _draw_spans.push_back({i, 1, static_cast<u8>(ref.scene), pass_of(m), m.receives_decals, materials});
        }
        _draw_plan_keys = keys;
        for (const auto& span : _draw_spans) {
            const auto first = _draw_order.begin() + span.first, last = first + span.count;
            const bool opaque =
                std::all_of(first, last, [&](u32 r) { return _refs[r].draw->material.blend == Blend3D::Opaque; });
            for (auto i = first; i != last; ++i)
                _draw_commands[*i].opaque_span = opaque;
        }
        _draw_plan_valid = true;
        ++ctx.stats.draw_plan_builds;
    }
    const u64 bytes = draw_plan_bytes();
    if (bytes > budget) {
        clear();
        return false;
    }
    ctx.stats.draw_plan_bytes = bytes;
    return false;
}

GpuRenderer3D::DrawCommand* GpuRenderer3D::main_command(FrameCtx& ctx, u32 r, bool materials) {
    if (!_draw_plan_valid || _refs[r].draw->material.shader.backend() || _refs[r].draw->material_live())
        return nullptr;
    auto& command = _draw_commands[r];
    const auto& ref = _refs[r];
    const auto* view = ctx.view;
    const u32 format = ctx.taa ? hdr_format : view->_format, samples = ctx.taa ? 1 : view->_samples;
    const BakedVariant baked = baked_variant(ctx, ref);
    const u64 key = u64(format) | (u64(samples) << 32) | (u64(ctx.taa) << 40) | (u64(ctx.main_velocity) << 41) |
                    (u64(ctx.fog) << 42) | (u64(ctx.lights_variant) << 43) | (u64(ref.retained != ~0u) << 44) |
                    (u64(materials) << 45) | (u64(baked) << 46) | (u64(_shader_without) << 48);
    const u64 revision = _owner->_pipelines.revision();
    if (command.pipeline_key != key || command.pipeline_revision != revision) {
        command.selection =
            material_pipeline(ref.draw->material, ref.skinned, ctx.taa, ctx.main_velocity, ctx.fog, ref.mesh);
        command.selection.opaque_depth = command.selection.opaque_depth && command.opaque_span;
        command.uniforms = material_uniforms(ref.draw->material, command.selection.unlit);
        command.pipeline = pipeline(MeshPipelineRequest{static_cast<SDL_GPUTextureFormat>(format), samples,
                                                        command.selection, ctx.main_velocity, ref.skinned, ctx.fog,
                                                        ctx.lights_variant, ref.retained != ~0u, materials, baked});
        command.pipeline_key = command.pipeline ? key : ~0ull; // failed allocations must remain retryable
        command.pipeline_revision = revision;
        ++ctx.stats.draw_pipeline_misses;
    } else {
        ++ctx.stats.draw_pipeline_hits;
    }
    return &command;
}

void GpuRenderer3D::retain_draw_materials(FrameCtx& ctx) {
    constexpr u32 limit = 4 * 1024 * 1024;
    const u32 budget = _draw_plan_valid && _draw_materials_available && !ctx.geometry_only
                           ? std::min(ctx.scene.debug.draw_command_budget, limit)
                           : 0;
    const u64 frame = _owner->_frame_serial;
    _draw_material_slots.fill(~0u);
    const auto drop = [&](DrawMaterials& table) {
        if (table.buffer)
            _draw_material_bytes -= table.buffer->size();
        if (table.surface)
            _draw_material_surface_bytes -= table.surface->size();
        table = {};
    };
    for (auto& table : _draw_material_tables) {
        const auto life = table.lifetime.lock();
        if (table.buffer && (!budget || !life || *life != table.scene))
            drop(table);
    }
    while (_draw_material_bytes > budget) {
        auto oldest = std::min_element(_draw_material_tables.begin(), _draw_material_tables.end(),
                                       [](const auto& a, const auto& b) {
                                           return (a.buffer ? a.used_frame : ~0ull) < (b.buffer ? b.used_frame : ~0ull);
                                       });
        drop(*oldest);
    }
    for (u32 s = 0; s < ctx.scenes.size() && budget; ++s) {
        const auto* source = ctx.scenes[s];
        if (!source ||
            !std::any_of(_refs.begin(), _refs.end(), [&](const DrawRef& ref) { return ref.scene == s && ref.direct; }))
            continue;
        const u64 id = source->draw_identity(), revision = source->draw_layout_revision();
        const u64 bytes = source->instances().size() * sizeof(MaterialUniforms);
        if (!bytes || bytes > budget)
            continue;
        u32 slot = ~0u;
        for (u32 i = 0; i < _draw_material_tables.size(); ++i)
            if (_draw_material_tables[i].buffer && _draw_material_tables[i].scene == id) {
                slot = i;
                break;
            }
        if (slot != ~0u) {
            auto& table = _draw_material_tables[slot];
            if ((!table.valid || table.revision != revision || table.buffer->size() != bytes) &&
                (table.used_frame == frame || table.upload_frame == frame))
                continue;
            if (table.buffer->size() != bytes) {
                drop(table);
                slot = ~0u;
            }
        }
        if (slot == ~0u) {
            // Idle payloads may make room, but never replace a table selected
            // by another view of this or the previous GPU frame.
            for (;;) {
                u32 free = ~0u, oldest = ~0u;
                for (u32 i = 0; i < _draw_material_tables.size(); ++i) {
                    const auto& table = _draw_material_tables[i];
                    if (!table.buffer)
                        free = i;
                    else if (table.used_frame + 1 < frame &&
                             (oldest == ~0u || table.used_frame < _draw_material_tables[oldest].used_frame))
                        oldest = i;
                }
                if (free != ~0u && _draw_material_bytes + bytes <= budget) {
                    slot = free;
                    break;
                }
                if (oldest == ~0u)
                    break;
                drop(_draw_material_tables[oldest]);
            }
            if (slot == ~0u)
                continue;
            auto& table = _draw_material_tables[slot];
            table.buffer = std::make_shared<GpuBuffer>(
                _device->create_buffer(SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, nullptr, static_cast<u32>(bytes)));
            table.scene = id;
            table.lifetime = source->draw_lifetime();
            _draw_material_bytes += bytes;
        }
        auto& table = _draw_material_tables[slot];
        if (!table.valid || table.revision != revision) {
            // Rows for every ref the scene's table may serve, bound this render or not: which of them read it depends
            // on the render (under TAA a morphing mesh or a surface that moves vertices streams instead), and the
            // table is made again only when the layout changes, so a render without TAA must find their rows filled.
            const std::function<void(std::span<u8>)> fill = [&](std::span<u8> out) {
                std::memset(out.data(), 0, out.size());
                for (const auto& ref : _refs)
                    if (ref.scene == s && ref.retainable) {
                        const auto material = material_uniforms(ref.draw->material, Unlit::Off);
                        for (u32 i = 0; i < ref.draw->count; ++i)
                            std::memcpy(out.data() + std::size_t(ref.draw->first + i) * sizeof(material), &material,
                                        sizeof(material));
                    }
            };
            _device->upload_storage_buffer(table.buffer->handle(), 0, static_cast<u32>(bytes), nullptr, true, &fill);
            // Surface shaders' parameters, for a scene with any: surface_param_count3d floats a copy, in the same
            // places. They come on top of the budget, which caps the records (at most 3.2 times as many bytes): counted
            // in it, a scene past the records' share would lose its table on every render and make it again.
            const bool surfaces = std::any_of(_refs.begin(), _refs.end(), [&](const DrawRef& ref) {
                return ref.scene == s && ref.retainable && ref.draw->material.surface.backend();
            });
            const u64 surface_bytes = source->instances().size() * sizeof(f32) * surface_param_count3d;
            if (!surfaces || (table.surface && table.surface->size() != surface_bytes)) {
                if (table.surface)
                    _draw_material_surface_bytes -= table.surface->size();
                table.surface.reset();
            }
            if (surfaces) {
                if (!table.surface) {
                    table.surface = std::make_shared<GpuBuffer>(_device->create_buffer(
                        SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, nullptr, static_cast<u32>(surface_bytes)));
                    _draw_material_surface_bytes += surface_bytes;
                }
                const std::function<void(std::span<u8>)> params = [&](std::span<u8> out) {
                    std::memset(out.data(), 0, out.size());
                    for (const auto& ref : _refs)
                        if (ref.scene == s && ref.retainable && ref.draw->material.surface.backend())
                            for (u32 i = 0; i < ref.draw->count; ++i)
                                std::memcpy(
                                    out.data() + std::size_t(ref.draw->first + i) * sizeof(f32) * surface_param_count3d,
                                    ref.draw->material.shader_params.data(), sizeof(f32) * surface_param_count3d);
                };
                _device->upload_storage_buffer(table.surface->handle(), 0, static_cast<u32>(surface_bytes), nullptr,
                                               true, &params);
                ctx.stats.draw_material_upload_bytes += surface_bytes;
            }
            table.valid = true;
            table.revision = revision;
            table.upload_frame = frame;
            ctx.stats.draw_material_upload_bytes += bytes;
        }
        table.used_frame = frame;
        _draw_material_slots[s] = slot;
    }
    ctx.stats.draw_material_gpu_bytes = _draw_material_bytes + _draw_material_surface_bytes;
}

bool GpuRenderer3D::prepare_main_indices(FrameCtx& ctx, u32 streamed_rows) {
    retain_draw_materials(ctx);
    _main_draw_list.clear();
    ctx.stats.draw_index_gpu_bytes = _main_draw_indices ? _main_draw_indices->size() : 0;
    u32 rows = streamed_rows;
    for (u32 slot : _draw_material_slots)
        if (slot != ~0u)
            rows += _draw_material_tables[slot].buffer->size() / sizeof(MaterialUniforms);
    if (!rows)
        return false;
    const u64 metadata = draw_plan_bytes() - _main_draw_list.capacity() * sizeof(u32);
    const std::size_t capacity = std::max<std::size_t>(_main_draw_list.capacity(), std::bit_ceil(rows));
    const u32 budget = std::min<u32>(ctx.scene.debug.draw_command_budget, 4 * 1024 * 1024);
    if (metadata + capacity * sizeof(u32) > budget)
        return false;
    // Reserve every admitted source row before interpreting the spans. Camera
    // changes then cannot grow the payload beyond the shared CPU cap.
    _main_draw_list.reserve(capacity);
    if (draw_plan_bytes() > budget) {
        std::vector<u32>().swap(_main_draw_list);
        ctx.stats.draw_plan_bytes = metadata;
        return false;
    }
    ctx.stats.draw_plan_bytes = draw_plan_bytes();
    return true;
}

void GpuRenderer3D::emit_draw_span(FrameCtx& ctx, const DrawSpan& span, bool materials) {
    DrawCommand* command = nullptr;
    u32 command_ref = ~0u, batch = ~0u, table = ~0u;
    u32 pending_first = 0, pending_count = 0;
    const auto flush = [&] {
        if (pending_count)
            _main_draw_list.insert(_main_draw_list.end(), _retained_visible.begin() + pending_first,
                                   _retained_visible.begin() + pending_first + pending_count);
    };
    for (u32 i = span.first; i < span.first + span.count; ++i) {
        const u32 r = _draw_order[i];
        const auto& ref = _refs[r];
        if (!ref.out_count())
            continue;
        // (A scattering material keeps a draw of its own: its subsurface block is not in the materials' table.)
        if (!(materials && span.materials && ref.direct && ref.levels == 1 && !ref.clustered &&
              (!ctx.baked || _baked_materials_available) && _draw_material_slots[ref.scene] != ~0u &&
              !ref.subsurface)) {
            _main_order.push_back({r, 0, 0, ref.scene, 0, false, false});
            batch = ~0u;
            continue;
        }
        if (!command) {
            command = main_command(ctx, r, true);
            command_ref = r;
            // Under TAA the main pass may write the velocity (prepass() decides, after this), and with a bake the draws
            // read it: then only the discard-free opaque stock variants have such versions
            // (pipeline(MeshPipelineRequest)), so only their spans merge. A span's rows share its mesh, maps, facing
            // and surface, and all are opaque or not: its first row's command speaks for them all.
            if (!command || command->selection.unlit != Unlit::Off || !command->pipeline ||
                command->selection.pass != Pass::Opaque ||
                ((ctx.taa || ctx.baked) && !(command->selection.opaque_depth && !command->selection.surface))) {
                command = nullptr; // allocation failures remain retryable
                batch = ~0u;
                _main_order.push_back({r, 0, 0, ref.scene, 0, false, false});
                continue;
            }
        }
        const u32 first = static_cast<u32>(_main_draw_list.size()) + pending_count, count = ref.level_seen[0];
        // Visibility prefixing often places successive rows next to one
        // another. Copy each contiguous index range once, without assuming
        // that sun-only rows or fallback draws share that layout.
        if (ref.level_first[0] != pending_first + pending_count) {
            flush();
            pending_first = ref.level_first[0];
            pending_count = 0;
        }
        pending_count += count;
        if (batch != ~0u && table == ref.retained) {
            // Static compatibility was proved by the span compiler. Within
            // it only a live instance-table change can split this batch.
            _main_order[batch].count += count;
            ++ctx.stats.main_merged_draws;
            continue;
        }
        if (!_main_order.empty() && _main_order.back().materials) {
            auto& previous = _main_order.back();
            const auto& before = _refs[previous.ref];
            const auto& prior = _draw_commands[previous.ref];
            // Keep the live adjacency rule: a culled incompatible span is no
            // barrier, while a visible fallback, scene or table change is.
            if (before.scene == ref.scene && before.mesh == ref.mesh && before.retained == ref.retained &&
                prior.pipeline == command->pipeline && prior.binding == command->binding &&
                before.draw->material.receives_decals == ref.draw->material.receives_decals) {
                previous.count += count;
                batch = static_cast<u32>(_main_order.size() - 1);
                table = ref.retained;
                ++ctx.stats.main_merged_draws;
                continue;
            }
        }
        // Only emitted representatives need a private command/uniform record;
        // all other rows in this span share its material-table pipeline.
        if (r != command_ref) {
            command = main_command(ctx, r, true);
            command_ref = r;
        }
        _main_order.push_back({r, first, count, ref.scene, 0, false, false, true});
        batch = static_cast<u32>(_main_order.size() - 1);
        table = ref.retained;
    }
    flush();
}

void GpuRenderer3D::order_draws(FrameCtx& ctx) {
    _composition_active = false;
    _composition_count = _composition_segments = 0;
    const bool rebuilt = prepare_draw_plan(ctx);
    // The draws in order: the scene, then the overlay; in each, opaque, then
    // alpha-blended (furthest first), then additive; then pipeline and mesh.
    const auto pass_of = [](const Material3D& m) {
        return m.wireframe                                              ? Pass::Wire
               : m.blend == Blend3D::Opaque || m.blend == Blend3D::Mask ? Pass::Opaque
               : m.blend == Blend3D::Alpha                              ? Pass::Alpha
                                                                        : Pass::Additive;
    };
    _order.clear();
    if (_draw_plan_valid) {
        for (u32 r : _draw_order)
            if (_refs[r].out_count())
                _order.push_back(r);
    } else {
        for (u32 r = 0; r < static_cast<u32>(_refs.size()); ++r) {
            if (_refs[r].out_count() > 0) {
                _order.push_back(r);
            }
        }
        // Source refs are ordered for the depth passes. The main pass has a separate per-copy composition
        // order below; a source batch's first instance must never stand in for its transparent copies' depths.
        struct SortRef {
            u64 group, mesh;
            u32 ref;
        };
        std::vector<SortRef> sorted;
        sorted.reserve(_order.size());
        for (const u32 r : _order) {
            const DrawRef& ref = _refs[r];
            const Pass pass = pass_of(ref.draw->material);
            const bool alpha = pass == Pass::Alpha;
            const u64 group =
                (u64(ref.scene) << 32) | (u64(pass) << 1) | u64(!alpha && ref.draw->material.double_sided);
            sorted.push_back({group, ref.mesh->serial, r});
        }
        std::stable_sort(sorted.begin(), sorted.end(), [](const SortRef& a, const SortRef& b) {
            if (a.group != b.group)
                return a.group < b.group;
            return a.mesh < b.mesh;
        });
        for (std::size_t i = 0; i < sorted.size(); ++i)
            _order[i] = sorted[i].ref;
    }
    if (ctx.geometry_only) {
        retain_draw_materials(ctx);
        ctx.stats.draw_index_gpu_bytes = _main_draw_indices ? _main_draw_indices->size() : 0;
        return;
    }
    const auto composition_started = std::chrono::steady_clock::now();
    prepare_particle_composition(ctx);
    const auto append_opaque = [&](bool batch_streams) {
        // With decals: the world's meshes that receive them first, then those that do not
        // (Material3D::receives_decals), drawn after the decals and so over them; the overlay's after both. Rounds: 0
        // everything (without decals), or 1 the world's receivers, 2 its others, 3 the overlay.
        for (const int round : {0, 1, 2, 3}) {
            if ((round == 0) == ctx.decals)
                continue;
            const DrawRef* previous = nullptr;
            for (const u32 r : _order) {
                const auto& ref = _refs[r];
                const auto pass = pass_of(ref.draw->material);
                if ((ctx.surface_stage == SurfaceStage3D::Opaque && pass != Pass::Opaque) ||
                    (ctx.surface_stage == SurfaceStage3D::Transparent && pass == Pass::Opaque))
                    continue;
                const int mine = ref.scene != 0 ? 3 : ref.draw->material.receives_decals ? 1 : 2;
                if (round != 0 && round != mine)
                    continue;
                if (ref.draw->material.blend != Blend3D::Alpha && ref.draw->material.blend != Blend3D::Additive) {
                    // Sorting can put many identical draws together even though their packed instances
                    // are interleaved. Index only actual runs, leaving other passes in their original order.
                    const bool eligible = batch_streams && ref.retainable && ref.retained == ~0u && ref.copies == 1 &&
                                          !ref.subsurface && !ref.mesh->dynamic &&
                                          !ref.draw->material.surface.backend();
                    if (eligible && previous && previous->mesh == ref.mesh && previous->scene == ref.scene &&
                        previous->draw->clip == ref.draw->clip && previous->draw->material == ref.draw->material) {
                        auto& item = _main_order.back();
                        if (!item.streamed_batch) {
                            item.streamed_batch = true;
                            item.first = static_cast<u32>(_main_draw_list.size());
                            item.count = 1;
                            _main_draw_list.push_back(previous->out_first());
                        }
                        _main_draw_list.push_back(ref.out_first());
                        ++item.count;
                        ++ctx.stats.main_merged_draws;
                        continue;
                    }
                    _main_order.push_back({r, 0, 0, ref.scene, 0, false, false});
                    previous = eligible ? &ref : nullptr;
                }
            }
        }
    };
    const auto append_particles = [&] {
        const auto& camera = ctx.scene.camera;
        for (u32 b = 0; b < _particle_batches.size(); ++b) {
            const auto& batch = _particle_batches[b];
            if (batch.composed)
                continue;
            if (batch.gpu || !batch.look.sort) { // GPU sources sort their slots on the device
                _main_order.push_back({b, batch.first, batch.count, 0, batch.depth, true, true});
                continue;
            }
            for (u32 n = 0; n < batch.count; ++n) {
                const auto& sprite = _particle_source[b][_particle_order[batch.first + n]];
                _main_order.push_back(
                    {b, batch.first + n, 1, 0, dot(sprite.position - camera.position, camera.forward()), true, true});
            }
        }
    };
    const auto composition_less = [](const MainItem& a, const MainItem& b) {
        if (a.scene != b.scene)
            return a.scene < b.scene;
        if (a.transparent != b.transparent)
            return !a.transparent;
        return a.transparent && a.depth > b.depth;
    };
    if (_draw_plan_valid) {
        // Camera-dependent work is confined to the transparent stream. Emit
        // the final opaque batches directly into the four composition blocks;
        // no per-source MainItems, compaction pass or block rotations.
        const bool materials = prepare_main_indices(ctx);
        append_particles();
        std::stable_sort(_main_order.begin(), _main_order.end(), composition_less);
        _main_transparent.swap(_main_order);
        _main_order.clear();
        auto transparent = _main_transparent.begin();
        for (u32 scene = 0; scene < ctx.scenes.size(); ++scene) {
            for (u32 round = 0; round < (ctx.decals && scene == 0 ? 2u : 1u); ++round)
                for (const auto& span : _draw_spans) {
                    if (span.scene != scene || (ctx.decals && scene == 0 && span.decals != (round == 0)) ||
                        (ctx.surface_stage == SurfaceStage3D::Opaque && span.pass != Pass::Opaque) ||
                        (ctx.surface_stage == SurfaceStage3D::Transparent && span.pass == Pass::Opaque))
                        continue;
                    emit_draw_span(ctx, span, materials);
                }
            const auto begin = transparent;
            while (transparent != _main_transparent.end() && transparent->scene == scene)
                ++transparent;
            _main_order.insert(_main_order.end(), begin, transparent);
        }
        _main_transparent.clear();
    } else {
        const bool can_index = rebuilt && _retained_enabled && (!ctx.taa || _taa_retained_available) && !ctx.baked &&
                               !ctx.prepared && !ctx.surface_only && _order.size() > 1;
        append_opaque(prepare_main_indices(ctx, can_index ? static_cast<u32>(_order.size()) : 0));
        append_particles();
        std::stable_sort(_main_order.begin(), _main_order.end(), composition_less);
    }
    if (!_main_draw_list.empty()) {
        const u32 bytes = static_cast<u32>(_main_draw_list.size() * sizeof(u32));
        ensure_buffer(_main_draw_indices, bytes, 4096, SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ);
        _device->upload_storage_buffer(_main_draw_indices->handle(), 0, bytes, _main_draw_list.data(), true);
        ctx.stats.draw_index_upload_bytes = bytes;
        ctx.stats.draw_index_gpu_bytes = _main_draw_indices->size();
    }
    std::size_t runs = 0;
    for (const auto item : _main_order) {
        if (runs && item.transparent && !(_composition_active && item.scene == 0)) {
            auto& last = _main_order[runs - 1];
            if (last.transparent && last.particle == item.particle && last.ref == item.ref &&
                last.scene == item.scene && last.first + last.count == item.first) {
                last.count += item.count;
                continue;
            }
        }
        _main_order[runs++] = item;
    }
    _main_order.resize(runs);
    if (_composition_active)
        order_particle_composition(ctx);
    ctx.stats.transparent_draw_runs = 0;
    for (const auto& item : _main_order)
        ctx.stats.transparent_draw_runs += item.transparent ? 1u : 0u;
    ctx.stats.composition_order_bytes = (_main_order.capacity() + _main_transparent.capacity()) * sizeof(MainItem);
    ctx.stats.transparent_sort_ms =
        std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - composition_started).count();
    // The overlay in front of the world, seen by its own camera, and the velocity pass for it.
    ctx.overlaid = std::any_of(_order.begin(), _order.end(), [&](u32 r) { return _refs[r].scene == 1; });
}

bool GpuRenderer3D::phase_skips(const DrawRef& ref) const {
    if (_phase == Phase::All) {
        return false;
    }
    const bool occluder = !dynamic_cast<const GpuMaterialShader3D*>(ref.draw->material.shader.backend().get());
    return _phase == Phase::First ? !occluder : occluder && !ref.clustered;
}

u32 GpuRenderer3D::phase_parts(const DrawRef& ref) const {
    if (_phase == Phase::All) {
        return cluster_both;
    }
    const bool occluder = !dynamic_cast<const GpuMaterialShader3D*>(ref.draw->material.shader.backend().get());
    return _phase == Phase::First ? cluster_first : occluder ? cluster_second : cluster_both;
}

// A clustered mesh's copies the camera sees, one draw each over its run of the frame's compacted indices (the
// camera's view); `stats`, when given, counts them as the pre-pass's. With Lod3D::occlusion the camera's clusters are
// in two index buffers (the first pass's and the second's): `phase_parts` says which this pass draws.
template <typename Binder, typename Uniforms>
void GpuRenderer3D::draw_cluster_copies(const DrawRef& ref, SDL_GPUCommandBuffer* commands, SDL_GPURenderPass* pass,
                                        Binder& binder, Uniforms& u, RenderDebugStats3D* stats) const {
    if (_gc.active) {
        for (u32 set = 0; set < (_gc.occlusion ? 2u : 1u); ++set) {
            if ((phase_parts(ref) & (1u << set)) == 0) {
                continue;
            }
            binder.bind_mesh(ref.mesh, cluster_index_buffer(set));
            draw_cluster_indirect(ref, commands, pass, u, 0, set);
            if (stats) {
                ++stats->ao_draws;
                stats->ao_instances += ref.level_seen[0];
            }
        }
        return;
    }
    for (u32 n = 0; n < ref.level_seen[0]; ++n) {
        const u32 slot = ref.level_first[0] + n;
        const ClusterRun run = _cluster_runs[slot][0];
        if (run.count == 0) {
            continue;
        }
        u.first[0] = slot;
        SDL_PushGPUVertexUniformData(commands, 0, &u, sizeof(u));
        (void)binder.draw(run.count, 1, run.first);
        if (stats) {
            ++stats->ao_draws;
            ++stats->ao_instances;
        }
    }
}

// The velocity pre-pass's draws of one scene's opaque meshes (the world's with the pre-pass, the overlay's alone).
void GpuRenderer3D::draw_velocity(FrameCtx& ctx, SDL_GPURenderPass* target_pass, u32 which,
                                  SDL_GPUTextureFormat depth_format) {
    RenderDebugStats3D& stats = ctx.stats;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    SDL_GPUBuffer* storage = ctx.storage;
    SDL_GPUBuffer* previous_storage = ctx.previous_storage;
    const GpuView3D* view = ctx.view;
    // (Without a streamed copy this frame there is no streamed previous buffer: a retained table's copies have theirs.)
    VelocityUniforms u{};
    std::memcpy(u.view_projection, ctx.drawn[which].m, sizeof(u.view_projection));
    put_clip(u.clip, ctx.scenes[which]);
    put_hidden(u.first, ctx.scenes[which]);
    std::memcpy(u.current, ctx.view_projections[which].m, sizeof(u.current));
    std::memcpy(u.prior, (ctx.taa_reset ? ctx.view_projections : view->_taa_prior)[which].m, sizeof(u.prior));
    // A skinned copy's shader also reads the joints (the frame's, each copy's first), and those of the frame before
    // (and where each copy's own start in them).
    std::array<SDL_GPUBuffer*, 7> buffers{
        storage, previous_storage, ctx.joints, ctx.joint_offsets, ctx.previous_joints, ctx.previous_joint_offsets,
        nullptr};
    std::array<SDL_GPUBuffer*, 3> morph_buffers{storage, previous_storage, nullptr};
    SDL_GPUBuffer* cluster_index = cluster_index_buffer();
    DrawBinder binder{target_pass};
    for (const u32 index : _order) {
        const DrawRef& ref = _refs[index];
        if (ref.scene != which || pass_of(ref.draw->material) != Pass::Opaque || (which == 0 && phase_skips(ref))) {
            continue;
        }
        if (ref.skinned && !(ctx.joints && ctx.joint_offsets && ctx.previous_joints && ctx.previous_joint_offsets)) {
            continue;
        }
        const bool retained = ref.retained != ~0u;
        if (retained ? !(_retained[ref.retained].previous && _retained_indices) : !previous_storage)
            continue;
        const Material3D& occluder = ref.draw->material;
        const bool cutout = occluder.blend == Blend3D::Mask;
        // A mesh with morph targets blended on the GPU: its previous positions are the vertices as drawn the frame
        // before (kept by this frame's first blend), or its vertices as they are when it was not blended this frame.
        const GpuSurfaceShader3D* surface = pass_surface(occluder);
        const bool morph = !retained && ref.mesh->morph && ref.mesh->previous && !(surface && surface->offsets()) &&
                           (ref.skinned ? bool(_prepass_velocity_morph_skinned_vertex_shader)
                                        : bool(_prepass_velocity_morph_vertex_shader));
        SDL_GPUShader* guide = nullptr;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
        if (ctx.glossy && which == 0)
            guide = _glossy_shader.handle();
#endif
        auto* p = velocity_pipeline(depth_format, !occluder.double_sided, cutout, ref.skinned, surface, morph, retained,
                                    guide);
        if (!p) {
            continue;
        }
        SDL_GPUBuffer* const before =
            morph ? (ref.mesh->blended_frame == _owner->_frame_serial ? ref.mesh->previous : ref.mesh->vertices)
                  : nullptr;
        buffers[6] = before;
        morph_buffers[2] = before;
        if (morph && which == 0 && before == ref.mesh->previous)
            ++stats.morph_velocity_draws;
        if (retained) {
            const std::array<SDL_GPUBuffer*, 3> rows{_retained[ref.retained].buffer->handle(),
                                                     _retained_indices->handle(),
                                                     _retained[ref.retained].previous->handle()};
            binder.bind_pipeline(p, rows.data(), 3);
        } else if (morph && !ref.skinned)
            binder.bind_pipeline(p, morph_buffers.data(), 3);
        else
            binder.bind_pipeline(p, buffers.data(), ref.skinned ? (morph ? 7 : 6) : 2);
        if (ref.clustered && !cluster_index) {
            continue;
        }
        binder.bind_mesh(ref.mesh, ref.clustered ? cluster_index : nullptr);
        if (ref.skinned) {
            binder.bind_skin(ref.mesh);
        }
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
        if (ctx.glossy && which == 0) {
            const auto* proxy = occluder.surface && !cutout ? gi_proxy(occluder) : nullptr;
            const bool baked = proxy && proxy->finish;
            const std::array<SDL_GPUTextureSamplerBinding, 2> maps{
                texture_binding(occluder.texture, occluder.wrap_u, occluder.wrap_v, occluder.texture_samplers[0]),
                baked ? texture_binding(proxy->finish, Wrap3D::Repeat, Wrap3D::Repeat)
                      : texture_binding(occluder.metallic_roughness, occluder.wrap_u, occluder.wrap_v,
                                        occluder.texture_samplers[1])};
            SDL_BindGPUFragmentSamplers(target_pass, 0, maps.data(), u32(maps.size()));
            const Vec4f guide[2]{
                {cutout ? occluder.alpha_cutoff : -1.f, occluder.roughness, baked ? 1.f : 0.f, 0},
                {occluder.uv_scale.x, occluder.uv_scale.y, occluder.uv_offset.x, occluder.uv_offset.y}};
            SDL_PushGPUFragmentUniformData(commands, 0, guide, sizeof(guide));
        }
#endif
        if (cutout && !(ctx.glossy && which == 0)) {
            bind_cutout(commands, target_pass, occluder);
        }
        bind_offset(commands, target_pass, occluder, ref.skinned);
        if (ref.clustered) {
            draw_cluster_copies(ref, commands, target_pass, binder, u, which == 0 ? &stats : nullptr);
            continue;
        }
        for (u32 l = 0; l < ref.levels; ++l) {
            if (ref.level_seen[l] == 0) {
                continue;
            }
            u.first[0] = ref.level_first[l];
            SDL_PushGPUVertexUniformData(commands, 0, &u, sizeof(u));
            (void)binder.draw(ref.mesh->levels[l].index_count, ref.level_seen[l], ref.mesh->levels[l].first_index);
            if (which == 0) {
                ++stats.ao_draws;
                stats.ao_instances += ref.level_seen[l];
            }
        }
    }
}

// AO/contact shading has consumed the normals. Reuse R for coverage/irradiance,
// preserve the opaque motion marker in G, and write layer reprojection in BA.
// Replaying coverage also works with a velocity pre-pass and arbitrary custom
// fragment shaders without changing their ABI.
bool GpuRenderer3D::reactive_pass(FrameCtx& ctx) {
    auto* view = ctx.view;
    // Revisions belong to each view's history, not just the renderer's current
    // cache hit: another view may have updated the same map in between.
    const bool map_receivers = ctx.shadow_history;
    u64 revision = 1469598103934665603ull;
    if (ctx.shadows && map_receivers) {
        taa_hash(revision, _shadow_generation);
        taa_hash(revision, _shadow_revision);
    }
    for (const auto& local : _local_views) {
        if (!local.wanted || !map_receivers)
            continue;
        taa_hash(revision, local.cache);
        taa_hash(revision, _local_cache[local.cache].revision);
    }
    taa_hash(revision, ctx.portal_sun.count);
    for (u32 i = 0; i < ctx.portal_sun.count; ++i) {
        taa_hash(revision, ctx.portal_sun.lights[i]);
        if (map_receivers && ctx.portal_sun.lights[i].aperture[3] >= 0) {
            taa_hash(revision, _local_cache[gi_sun_cache + 1 + 2 * i].revision);
            taa_hash(revision, _local_cache[gi_sun_cache + 2 + 2 * i].revision);
        }
    }
    // Each used local map's fingerprint already includes its allocation
    // generation. Expiring an unused array must not reset another map's readers.
    taa_hash(revision, ctx.lu);
    taa_hash(revision, ctx.scene.lights.sun.color);
    taa_hash(revision, ctx.scene.lights.fill.color);
    taa_hash(revision, ctx.scene.lights.ambient);
    taa_hash(revision, ctx.scene.lights.ground_ambient.color);
    for (const auto& chosen : ctx.chosen) {
        taa_hash(revision, chosen.second->position);
        taa_hash(revision, chosen.second->color);
        taa_hash(revision, chosen.second->radius);
        taa_hash(revision, chosen.second->size);
    }
    ctx.shadow_revision = revision;
    ctx.shadow_changed = revision != view->_taa_shadow_revision;
    SDL_GPUColorTargetInfo target{};
    target.texture = view->_ao_normals.handle();
    target.load_op = SDL_GPU_LOADOP_LOAD;
    target.store_op = SDL_GPU_STOREOP_STORE;
    auto depth = depth_target(view->_taa_depth.handle(),
                              _taa_depth_sampled ? SDL_GPU_STOREOP_STORE : SDL_GPU_STOREOP_DONT_CARE, false);
    depth.load_op = SDL_GPU_LOADOP_LOAD;
    auto* pass = SDL_BeginGPURenderPass(ctx.commands, &target, 1, &depth);
    if (!pass)
        return false;
    set_viewport(pass, view->_size.x, view->_size.y, 0, ctx.overlaid ? overlay_split : 1);
    // Coverage must follow the colour pass's per-copy order. A source-wide
    // replay can overwrite a fresh foreground sprite with a matched sprite or
    // glass behind it, giving the resolve the wrong layer's motion history.
    std::vector<std::array<Vec4f, 2>> coverage_flags(_refs.size());
    for (const auto index : _order) {
        const auto& ref = _refs[index];
        const auto& material = ref.draw->material;
        if (pass_of(material) == Pass::Opaque)
            continue;
        u64 key = 1469598103934665603ull;
        taa_hash(key, ref.mesh->serial);
        const bool unstable = taa_material_hash(key, material, material.texture.backend().get());
        const auto first = _taa_copy_refs[index].effect;
        bool changed = unstable;
        for (u32 i = 0; i < ref.draw->count; ++i) {
            u64 effect = key;
            taa_hash(effect, ref.instances[i].tint);
            view->_taa_now.effects[first + i] = effect;
            const auto previous = _taa_matched[first + i];
            changed |= previous >= view->_taa_last.effects.size() || view->_taa_last.effects[previous] != effect;
            taa_hash(ctx.coverage_key, effect);
            taa_hash(ctx.coverage_key, ref.instances[i].transform);
        }
        coverage_flags[index] = {
            Vec4f{material.shader.backend() ? 1.0f : 0.0f, changed ? 1.0f : 0.0f, 0, 0},
            Vec4f{material.uv_scale.x, material.uv_scale.y, material.uv_offset.x, material.uv_offset.y}};
    }
    DrawBinder binder{pass};
    _phase = Phase::All;
    for (const auto& item : _main_order) {
        const u32 which = item.scene;
        set_viewport(pass, view->_size.x, view->_size.y, which ? overlay_split : 0,
                     !which && ctx.overlaid ? overlay_split : 1);
        if (item.particle) {
            const auto before = ctx.stats.taa_reactive_draws;
            if (item.ref == ~0u)
                draw_particle_composition(ctx, pass, true, item.first);
            else
                draw_particles(ctx, pass, true, item.ref, item.first, item.count);
            binder.reset();
            if (ctx.stats.taa_reactive_draws != before + 1) {
                SDL_EndGPURenderPass(pass);
                return false;
            }
            continue;
        }
        const auto& ref = _refs[item.ref];
        const auto& material = ref.draw->material;
        if (pass_of(material) == Pass::Opaque)
            continue;
        if (ref.skinned && !(ctx.joints && ctx.joint_offsets))
            continue;
        if (ref.retained != ~0u) {
            SDL_EndGPURenderPass(pass);
            return false;
        }
        VelocityUniforms u{};
        std::memcpy(u.view_projection, ctx.drawn[which].m, sizeof(u.view_projection));
        put_clip(u.clip, ctx.scenes[which]);
        put_hidden(u.first, ctx.scenes[which]);
        std::memcpy(u.current, ctx.view_projections[which].m, sizeof(u.current));
        std::memcpy(u.prior, view->_taa_prior[which].m, sizeof(u.prior));
        const auto coverage = material.wireframe ? Pass::ReactiveWire : Pass::Reactive;
        auto* pipeline = this->pipeline(hdr_format, 1, !material.double_sided, coverage, false, nullptr, false,
                                        ref.skinned, false, false, Unlit::Off, false);
        if (!pipeline) {
            SDL_EndGPURenderPass(pass);
            return false;
        }
        const std::array<SDL_GPUBuffer*, 6> buffers{ctx.storage,         ctx.previous_storage,
                                                    ctx.joints,          ctx.joint_offsets,
                                                    ctx.previous_joints, ctx.previous_joint_offsets};
        binder.bind_pipeline(pipeline, buffers.data(), ref.skinned ? 6 : 2);
        binder.bind_mesh(ref.mesh, ref.clustered ? cluster_index_buffer() : nullptr);
        if (ref.skinned)
            binder.bind_skin(ref.mesh);
        const auto picture =
            texture_binding(material.texture, material.wrap_u, material.wrap_v, material.texture_samplers[0]);
        SDL_BindGPUFragmentSamplers(pass, 0, &picture, 1);
        const auto& flags = coverage_flags[item.ref];
        SDL_PushGPUFragmentUniformData(ctx.commands, 0, flags.data(), sizeof(flags));
        if (ref.clustered) {
            draw_cluster_copies(ref, ctx.commands, pass, binder, u, nullptr);
            if (_gc.active) {
                const auto parts = phase_parts(ref);
                ctx.stats.taa_reactive_draws += (parts & 1 ? 1 : 0) + (parts & 2 ? 1 : 0);
            } else {
                for (u32 n = 0; n < ref.level_seen[0]; ++n)
                    ctx.stats.taa_reactive_draws += _cluster_runs[ref.level_first[0] + n][0].count ? 1 : 0;
            }
            continue;
        }
        for (u32 level = 0; level < ref.levels; ++level) {
            const u32 count = item.transparent ? item.count : ref.level_seen[level];
            if (!count)
                continue;
            u.first[0] = item.transparent ? item.first : ref.level_first[level];
            SDL_PushGPUVertexUniformData(ctx.commands, 0, &u, sizeof(u));
            const auto& mesh = ref.mesh->levels[level];
            (void)binder.draw(mesh.index_count, count, mesh.first_index);
            ++ctx.stats.taa_reactive_draws;
        }
    }
    SDL_EndGPURenderPass(pass);
    return true;
}

bool GpuRenderer3D::draw_geometry(FrameCtx& ctx, SDL_GPURenderPass* prepass, SDL_GPUTextureFormat depth, bool second) {
    GpuView3D* view = ctx.view;
    auto& stats = ctx.stats;
    auto* commands = ctx.commands;
    auto* storage = ctx.storage;
    bool complete = true;
    const u32 draws_before = stats.ao_draws, instances_before = stats.ao_instances;
    set_viewport(prepass, view->extent().x, view->extent().y);
    DrawUniforms u{};
    std::memcpy(u.view_projection, ctx.drawn[0].m, sizeof(u.view_projection));
    put_clip(u.clip, ctx.scenes[0]);
    put_hidden(u.first, ctx.scenes[0]);
    SDL_GPUBuffer* cluster_index = cluster_index_buffer();
    DrawBinder binder{prepass};
    _phase = !ctx.occlusion ? Phase::All : second ? Phase::Second : Phase::First;
    if (ctx.taa) {
        draw_velocity(ctx, prepass, 0, depth);
    }
    for (const u32 index : _order) {
        const DrawRef& ref = _refs[index];
        if (ctx.taa || ref.scene != 0 || pass_of(ref.draw->material) != Pass::Opaque || phase_skips(ref)) {
            continue;
        }
        if (ref.skinned && (!ctx.joints || !ctx.joint_offsets)) {
            continue;
        }
        const Material3D& occluder = ref.draw->material;
        const bool cutout = occluder.blend == Blend3D::Mask;
        SDL_GPUGraphicsPipeline* p = geometry_pipeline(depth, !occluder.double_sided, cutout, ref.skinned,
                                                       ref.retained != ~0u, pass_surface(occluder));
        if (!p) {
            complete = false;
            continue;
        }
        const std::array<SDL_GPUBuffer*, 3> skinned_buffers{storage, ctx.joints, ctx.joint_offsets};
        const std::array<SDL_GPUBuffer*, 2> retained_buffers{
            ref.retained != ~0u ? _retained[ref.retained].buffer->handle() : nullptr,
            _retained_indices ? _retained_indices->handle() : nullptr};
        binder.bind_pipeline(p,
                             ref.retained != ~0u ? retained_buffers.data()
                             : ref.skinned       ? skinned_buffers.data()
                                                 : &storage,
                             ref.retained != ~0u ? 2
                             : ref.skinned       ? 3
                                                 : 1);
        if (ref.clustered && !cluster_index) {
            continue;
        }
        binder.bind_mesh(ref.mesh, ref.clustered ? cluster_index : nullptr);
        if (ref.skinned) {
            binder.bind_skin(ref.mesh);
        }
        if (cutout) {
            bind_cutout(commands, prepass, occluder);
        }
        bind_offset(commands, prepass, occluder, ref.skinned);
        if (ref.clustered) {
            draw_cluster_copies(ref, commands, prepass, binder, u, &stats);
            continue;
        }
        for (u32 l = 0; l < ref.levels; ++l) {
            if (ref.level_seen[l] == 0) {
                continue;
            }
            u.first[0] = ref.level_first[l];
            SDL_PushGPUVertexUniformData(commands, 0, &u, sizeof(u));
            (void)binder.draw(ref.mesh->levels[l].index_count, ref.level_seen[l], ref.mesh->levels[l].first_index);
            ++stats.ao_draws;
            stats.ao_instances += ref.level_seen[l];
        }
    }
    // The camera's turn over the pixels nothing was drawn on (the far depth), so that the resolve reprojects
    // the sky.
    if (ctx.taa && ctx.sky_pass && (!ctx.occlusion || second)) {
        draw_sky(ctx, prepass, 2);
    }
    _phase = Phase::All;
    stats.geometry_draws += stats.ao_draws - draws_before;
    stats.geometry_instances += stats.ao_instances - instances_before;
    return complete;
}

void GpuRenderer3D::prepass(FrameCtx& ctx) {
    KIN_PROFILE_SCOPE("render3d.prepass");
    GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    RenderDebugStats3D& stats = ctx.stats;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    SDL_GPUBuffer* storage = ctx.storage;
    // Ambient occlusion and contact shadows: the opaque meshes' depth and
    // normals (one sample whatever the view's: the main pass, multisampled,
    // can't share the depth; drawn once for both), then GTAO and its blur, and
    // the march toward the sun and its blur, in compute. The same copies the
    // camera sees, from the same instance buffer. The contact shadows are
    // marched in compute into a texture rather than in mesh.frag: the main
    // pass shades every fragment of the overdraw, the march only each pixel
    // once, and mesh.frag stays one texture read.
    const AmbientOcclusion3D& ao = scene.ambient_occlusion;
    if (ao.enabled && !_ao_available) {
        warn_once(_ao_warned, "3D: ambient occlusion asked for, but this device cannot do it: off");
    }
    const bool want_contact = ctx.contact_wanted;
    if (want_contact && !_ao_available) {
        warn_once(_contact_warned, "3D: contact shadows asked for, but this device cannot do it: off");
    }
    ctx.previous_storage = ctx.taa && _previous ? _previous->handle() : nullptr;
    ctx.previous_joints = ctx.taa && _previous_joints ? _previous_joints->handle() : nullptr;
    ctx.previous_joint_offsets = ctx.taa && _previous_joint_offsets ? _previous_joint_offsets->handle() : nullptr;
    ctx.velocity_drawn = false; // the pre-pass began, so _ao_normals holds this frame's velocity
    // A successful GI update also needs a depth prepass. A failed one can still use main velocity.
    ctx.main_velocity = ctx.main_velocity && !ctx.gi_lit;
    if (!ctx.main_velocity &&
        (view->_post.filter || ao.enabled || want_contact || ctx.taa || ctx.soft_particles || ctx.gi_lit ||
         ctx.fog_sun_wanted || ctx.fog_volume_wanted || ctx.decals || ctx.ssr_wanted || ctx.dof_prepass ||
         ctx.sss_wanted || ctx.cloud_shadow_wanted || ctx.ray_shadow) &&
        _ao_available && (view->_post.filter || storage || ctx.taa || stats.retained_instances || ctx.ray_shadow) &&
        ensure_ao_targets(*view, ao.half_resolution, ao.enabled, want_contact, ctx.taa)) {
        SDL_GPUColorTargetInfo target{};
        target.texture = view->_ao_normals.handle();
        target.clear_color = {0.0f, 0.0f, 0.0f, 0.0f};
        target.load_op = SDL_GPU_LOADOP_CLEAR;
        target.store_op = SDL_GPU_STOREOP_STORE;
        target.cycle = true;
        // Reverse Z: the far plane, which the compute reads as sky.
        const SDL_GPUDepthStencilTargetInfo prepass_depth =
            depth_target(view->_ao_depth.handle(), SDL_GPU_STOREOP_STORE, /*cycle=*/true);
        std::array<SDL_GPUColorTargetInfo, 2> targets{target};
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
        ctx.glossy = prepare_glossy(ctx);
        if (ctx.glossy) {
            targets[1] = target;
            targets[1].texture = view->_glossy_material.handle();
        }
#endif
        const u32 target_count = ctx.glossy ? 2 : 1;
        // With Lod3D::occlusion the pre-pass is two passes: the opaque meshes and the first pass's clusters, then (once
        // the depth pyramid is built from that and the second pass has tested the rest against it) the second pass's
        // clusters.
        const auto draw_all = [&](SDL_GPURenderPass* pass, bool second) {
            return draw_geometry(ctx, pass, _ao_depth_format, second);
        };
        const auto record = [&] {
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
            if (ctx.gpu_timestamps)
                view->_gpu_timer->mark(*_owner->_frame, ctx.gpu_timestamps, NativeGpuPhase3D::Geometry, false);
#endif
            const PassMarker geometry_marker{commands, _gpu_markers, "kin3d.prepass_geometry"};
            auto* prepass = SDL_BeginGPURenderPass(commands, targets.data(), target_count, &prepass_depth);
            if (!prepass)
                return false;
            ctx.velocity_drawn = true;
            ctx.prepass_ran = true;
            bool complete = draw_all(prepass, /*second=*/false);
            SDL_EndGPURenderPass(prepass);
            if (ctx.occlusion) {
                build_depth_pyramid(ctx, view->_ao_depth);
                cluster_pass_gpu(ctx, 2);
                for (auto& keep : targets) {
                    keep.load_op = SDL_GPU_LOADOP_LOAD;
                    keep.cycle = false;
                }
                SDL_GPUDepthStencilTargetInfo keep_depth = prepass_depth;
                keep_depth.load_op = SDL_GPU_LOADOP_LOAD;
                keep_depth.cycle = false;
                if (SDL_GPURenderPass* rest =
                        SDL_BeginGPURenderPass(commands, targets.data(), target_count, &keep_depth)) {
                    complete = draw_all(rest, /*second=*/true) && complete;
                    SDL_EndGPURenderPass(rest);
                } else {
                    complete = false;
                }
            }
            if (!ctx.taa) {
                ctx.main_projection = scene.camera.projection_matrix(ctx.aspect);
            }
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
            if (ctx.gpu_timestamps)
                view->_gpu_timer->mark(*_owner->_frame, ctx.gpu_timestamps, NativeGpuPhase3D::Geometry, true);
#endif
            return complete;
        };
        stats.geometry_graph_reused = stats.graph_reused;
        ctx.geometry_ready = record();
    }
}

void GpuRenderer3D::overlay_velocity(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    SDL_GPUBuffer* previous_storage = ctx.previous_storage;
    // The overlay's velocity (temporal anti-aliasing): drawn over the pre-pass's
    // normals and velocity, against a depth of its own (the main pass's, which it
    // clears after), so that the gun is not given the velocity of the world behind
    // it. The compute passes that read the pre-pass are recorded already.
    if (ctx.taa && !ctx.main_velocity && ctx.overlaid && previous_storage) {
        SDL_GPUColorTargetInfo target{};
        target.texture = view->_ao_normals.handle();
        target.load_op = SDL_GPU_LOADOP_LOAD;
        target.store_op = SDL_GPU_STOREOP_STORE;
        const SDL_GPUDepthStencilTargetInfo overlay_depth =
            depth_target(view->_taa_depth.handle(), SDL_GPU_STOREOP_DONT_CARE, /*cycle=*/true);
        if (SDL_GPURenderPass* gun = SDL_BeginGPURenderPass(commands, &target, 1, &overlay_depth)) {
            set_viewport(gun, view->_size.x, view->_size.y);
            draw_velocity(ctx, gun, 1, _depth_format);
            SDL_EndGPURenderPass(gun);
        }
    }
}

void GpuRenderer3D::prepare_decals(FrameCtx& ctx) {
    _decal_runs.clear();
    _decal_records.clear();
    if (!ctx.decals)
        return;
    const Scene3D& scene = ctx.scene;
    const Camera3D& camera = scene.camera;
    // The drawing order: by `order`, then by picture (each picture where it first appears among its order's decals),
    // then as added. Stable, so equal keys keep the order given.
    const auto decals = scene.decals();
    _decal_order.resize(decals.size());
    _decal_group.resize(decals.size());
    std::map<std::tuple<i32, const void*, const void*, Wrap3D>, u32> first_of;
    for (u32 i = 0; i < decals.size(); ++i) {
        const Decal3D& d = decals[i];
        _decal_order[i] = i;
        _decal_group[i] =
            first_of.try_emplace({d.order, d.texture.backend().get(), d.normal.backend().get(), d.wrap}, i)
                .first->second;
    }
    std::stable_sort(_decal_order.begin(), _decal_order.end(), [&](u32 a, u32 b) {
        return decals[a].order != decals[b].order ? decals[a].order < decals[b].order
                                                  : _decal_group[a] < _decal_group[b];
    });
    for (const u32 index : _decal_order) {
        const Decal3D& decal = decals[index];
        // Out of the view: the sphere round its box.
        const Mat4f& m = decal.transform;
        const f32 reach = 0.5f * std::sqrt(m.at(0, 0) * m.at(0, 0) + m.at(1, 0) * m.at(1, 0) + m.at(2, 0) * m.at(2, 0) +
                                           m.at(0, 1) * m.at(0, 1) + m.at(1, 1) * m.at(1, 1) + m.at(2, 1) * m.at(2, 1) +
                                           m.at(0, 2) * m.at(0, 2) + m.at(1, 2) * m.at(1, 2) + m.at(2, 2) * m.at(2, 2));
        if (!sphere_in(ctx.frustums[0], {m.at(0, 3), m.at(1, 3), m.at(2, 3)}, reach)) {
            ++ctx.stats.decals_culled;
            continue;
        }
        const Mat4f to_decal = decal.transform.inverse();
        // Inside: the camera within the box grown by its near plane (in the box's units, along each axis).
        const Vec3f eye = to_decal.apply(camera.position);
        const f32 near = std::max(camera.z_near, 0.0f) * 2.0f;
        bool inside = true;
        for (int axis = 0; axis < 3; ++axis) {
            const Vec3f column{m.at(0, axis), m.at(1, axis), m.at(2, axis)};
            const f32 scale = std::max(length(column), 1e-6f);
            const f32 e = axis == 0 ? eye.x : axis == 1 ? eye.y : eye.z;
            inside = inside && std::abs(e) <= 0.5f + near / scale;
        }
        const bool mirrored = m.determinant() < 0.0f;
        DecalRecord record{};
        std::memcpy(record.model, m.m, sizeof(record.model));
        std::memcpy(record.to_decal, to_decal.m, sizeof(record.to_decal));
        const LinearColor c = to_linear(decal.color);
        put(record.colour, {c.r, c.g, c.b}, c.a);
        put(record.surface,
            {decal.roughness, std::clamp(decal.metallic, 0.0f, 1.0f), decal.normal ? decal.normal_strength : 0.0f},
            std::max(decal.emission, 0.0f));
        put(record.fade, {std::clamp(decal.normal_fade, 0.0f, 1.0f), std::clamp(decal.depth_fade, 0.0f, 1.0f), 0.0f},
            0.0f);
        // A run: decals one after another (in the drawing order) with the same pictures, sampler and pipeline.
        const u32 at = static_cast<u32>(_decal_records.size());
        _decal_records.push_back(record);
        DecalRun* last = _decal_runs.empty() ? nullptr : &_decal_runs.back();
        if (last && last->texture == decal.texture && last->normal == decal.normal && last->wrap == decal.wrap &&
            last->inside == inside && last->mirrored == mirrored) {
            ++last->count;
        } else {
            _decal_runs.push_back({at, 1, decal.texture, decal.normal, decal.wrap, inside, mirrored});
            for (const Texture* t : {&decal.texture, &decal.normal}) {
                if (*t) {
                    _owner->retain(*t);
                    if (const auto* gpu = dynamic_cast<const GpuTextureBackend*>(t->backend().get()))
                        gpu->mark_material_read(_owner->_frame_serial);
                }
            }
        }
    }
    // One upload of the frame's records, before its passes (cycled: a frame still drawing reads its own).
    if (!_decal_records.empty()) {
        const u32 bytes = static_cast<u32>(_decal_records.size() * sizeof(DecalRecord));
        ensure_buffer(_decal_buffer, bytes, 64 * sizeof(DecalRecord), SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ);
        _device->upload_storage_buffer(_decal_buffer->handle(), 0, bytes, _decal_records.data(), true);
    }
}

namespace {
struct DecalDraw { // decal.vert's
    f32 view_projection[16], to_world[16];
    u32 first[4];
};
} // namespace

SDL_GPUGraphicsPipeline* GpuRenderer3D::decal_pipeline(SDL_GPUTextureFormat format, SDL_GPUSampleCount samples,
                                                       bool inside, bool mirrored, bool baked) const {
    const bool front = !inside;
    return _owner->_pipelines.get(
        GpuPipelineKey{.vertex = _decal_vertex_shader.handle(),
                       .fragment = baked ? _decal_baked_shader.handle() : _decal_shader.handle(),
                       .blend = GpuBlendMode::Premultiplied,
                       .format = format,
                       .layout = GpuVertexLayout::None,
                       .depth_stencil = _depth_format,
                       .depth = front ? GpuDepthTest::Test : GpuDepthTest::None,
                       .cull = front != mirrored ? GpuCull::Back : GpuCull::Front,
                       .samples = samples});
}

void GpuRenderer3D::draw_decals(FrameCtx& ctx, SDL_GPURenderPass* pass,
                                std::array<SDL_GPUTextureSamplerBinding, 12> shared) {
    GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    if (_decal_runs.empty() || !_decal_buffer || !view->_ao_depth || !view->_ao_normals || !_decal_shader ||
        !_decal_vertex_shader)
        return;
    const SDL_GPUTextureFormat format = ctx.taa ? hdr_format : view->_format;
    const SDL_GPUSampleCount samples = sample_count(ctx.taa ? 1u : view->_samples);
    // Front faces tested against the scene's depth where the camera is outside the box (what is in front of the box
    // hides it, a custom-shader mesh included); back faces untested where it is inside (the front ones are behind it).
    // With a bake: the probes' light (the Baked lights are in it, and drawn nowhere else).
    const bool baked = ctx.baked && _decal_baked_shader;
    const auto pipeline_for = [&](bool inside, bool mirrored) {
        return decal_pipeline(format, samples, inside, mirrored, baked);
    };
    // The material block the lighting reads: receives the sun's shadow, in the pre-pass (so its occlusion applies).
    const MaterialUniforms material{{0, 0, 1, 0}, {0, 1, 1, 1}, {0, 0, 1, 0}, {0, 0, 0, 0}, {1, 1, 0, 0}};
    SDL_PushGPUFragmentUniformData(commands, 1, &material, sizeof(material));
    // Slot 2, the custom layout's parameters and fog (as a custom material's: the scene's fog), and slot 3 its lights.
    auto custom = std::make_unique<CustomFogUniforms>();
    if (ctx.fog) {
        const bool orthographic = scene.camera.projection == Projection3D::Orthographic;
        fill_fog(custom->fog.fog, ctx.fog_look, ctx.fog_sky, orthographic);
        custom->fog.fog.view[2] = ctx.fog_sun ? 1.0f : 0.0f;
        fill_atmosphere(custom->fog.sky, ctx.fog_sky, scene.lights.sun.direction);
        if (custom->fog.fog.colour[3] > 0.5f) {
            _fog_table.update(ctx.fog_sky, scene.lights.sun.direction);
            std::memcpy(custom->fog.table, _fog_table.values.data(), sizeof(custom->fog.table));
        }
        custom->fog.fog.view[1] = 1.0f;
    }
    SDL_PushGPUFragmentUniformData(commands, 2, custom.get(),
                                   ctx.fog ? sizeof(CustomFogUniforms)
                                           : sizeof(CustomUniforms) + sizeof(FogParamUniforms));
    push_local_lights(ctx, 0, 3);
    DecalDraw u{};
    std::memcpy(u.view_projection, ctx.drawn[0].m, sizeof(u.view_projection));
    // (The shader takes a pixel's place over the whole targets: in a view that renders part of them, over the part.)
    const f32 sx = static_cast<f32>(view->_size.x) / static_cast<f32>(std::max(view->extent().x, 1)),
              sy = static_cast<f32>(view->_size.y) / static_cast<f32>(std::max(view->extent().y, 1));
    const Mat4f to_world =
        ctx.drawn[0].inverse() * Mat4f::translation({sx - 1.0f, 1.0f - sy, 0.0f}) * Mat4f::scaling({sx, sy, 1.0f});
    std::memcpy(u.to_world, to_world.m, sizeof(u.to_world));
    std::array<SDL_GPUTextureSamplerBinding, 15> samplers{};
    std::copy(shared.begin(), shared.end(), samplers.begin());
    const SDL_GPUTextureSamplerBinding white{_owner->_white.handle(), _owner->_sampler_linear};
    samplers[2] = samplers[4] = samplers[5] = white;
    samplers[12] = {view->_ao_depth.handle(), _point_sampler};
    samplers[13] = {view->_ao_normals.handle(), _point_sampler};
    if (baked)
        samplers[14] = {ctx.baked->probes.handle(), _owner->_sampler_linear};
    SDL_GPUGraphicsPipeline* bound = nullptr;
    SDL_GPUBuffer* const records = _decal_buffer->handle();
    for (const DecalRun& run : _decal_runs) {
        SDL_GPUGraphicsPipeline* p = pipeline_for(run.inside, run.mirrored);
        if (!p)
            continue;
        if (p != bound) {
            SDL_BindGPUGraphicsPipeline(pass, p);
            SDL_BindGPUVertexStorageBuffers(pass, 0, &records, 1);
            bound = p;
        }
        samplers[0] = texture_binding(run.texture, run.wrap, run.wrap, std::nullopt);
        samplers[3] = texture_binding(run.normal, run.wrap, run.wrap, std::nullopt);
        SDL_BindGPUFragmentSamplers(pass, 0, samplers.data(), baked ? 15u : 14u);
        u.first[0] = run.first;
        SDL_PushGPUVertexUniformData(commands, 0, &u, sizeof(u));
        SDL_DrawGPUPrimitives(pass, 36, run.count, 0, 0);
        ctx.stats.decals_drawn += run.count;
        ++ctx.stats.decal_draws;
        ++ctx.stats.draws;
    }
}

void GpuRenderer3D::cover_scattered(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    if (_decal_runs.empty() || !_decal_buffer || !view->_ao_normals || !_decal_cover_shader || !_decal_vertex_shader)
        return;
    SDL_GPUColorTargetInfo target{};
    target.texture = view->_sss_scattered.handle();
    target.load_op = SDL_GPU_LOADOP_LOAD;
    target.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(ctx.commands, &target, 1, nullptr);
    if (!pass)
        return;
    set_viewport(pass, view->_size.x, view->_size.y);
    DecalDraw u{};
    std::memcpy(u.view_projection, ctx.drawn[0].m, sizeof(u.view_projection));
    const Mat4f to_world = ctx.drawn[0].inverse();
    std::memcpy(u.to_world, to_world.m, sizeof(u.to_world));
    const f32 flags[4] = {1.0f / static_cast<f32>(view->_size.x), 1.0f / static_cast<f32>(view->_size.y),
                          _owner->_color_texture_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM ? 1.0f : 0.0f, 0.0f};
    SDL_PushGPUFragmentUniformData(ctx.commands, 0, flags, sizeof(flags));
    SDL_GPUBuffer* const records = _decal_buffer->handle();
    SDL_GPUGraphicsPipeline* bound = nullptr;
    for (const DecalRun& run : _decal_runs) {
        // (Back faces, untested: the shader leaves what is outside the box.)
        SDL_GPUGraphicsPipeline* p =
            _owner->_pipelines.get(GpuPipelineKey{.vertex = _decal_vertex_shader.handle(),
                                                  .fragment = _decal_cover_shader.handle(),
                                                  .blend = GpuBlendMode::Premultiplied,
                                                  .format = hdr_format,
                                                  .layout = GpuVertexLayout::None,
                                                  .cull = run.mirrored ? GpuCull::Back : GpuCull::Front,
                                                  .samples = SDL_GPU_SAMPLECOUNT_1});
        if (!p)
            continue;
        if (p != bound) {
            SDL_BindGPUGraphicsPipeline(pass, p);
            SDL_BindGPUVertexStorageBuffers(pass, 0, &records, 1);
            bound = p;
        }
        const std::array<SDL_GPUTextureSamplerBinding, 4> samplers{
            texture_binding(run.texture, run.wrap, run.wrap, std::nullopt),
            SDL_GPUTextureSamplerBinding{view->_ao_depth.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{view->_ao_normals.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{view->_sss_light.handle(), _point_sampler}};
        SDL_BindGPUFragmentSamplers(pass, 0, samplers.data(), static_cast<u32>(samplers.size()));
        u.first[0] = run.first;
        SDL_PushGPUVertexUniformData(ctx.commands, 0, &u, sizeof(u));
        SDL_DrawGPUPrimitives(pass, 36, run.count, 0, 0);
    }
    SDL_EndGPURenderPass(pass);
}

// The lit shaders' features nothing in this frame turns on (push_frame_uniforms and the lights' block then hold the
// value each one's own test refuses). What a scene has decides where it can, not what this view sees of it, and a view
// waits until its answer holds still: each new set is every material's pipelines again.
u32 GpuRenderer3D::unused_shader_features(const FrameCtx& ctx) {
    const Scene3D& scene = ctx.scene;
    const Lights3D& lights = scene.lights;
    if (!scene.debug.shaders_without_unused)
        return 0;
    const auto drawn = [&](const auto& light) { return !(ctx.baked && light.bake == LightBake3D::Baked); };
    const bool lamps = std::ranges::any_of(lights.points, drawn) || std::ranges::any_of(lights.spots, drawn);
    const bool listed = !ctx.chosen.empty() || !ctx.spots.empty() || ctx.lu.local[1] > 0.0f;
    const LinearRgb& fill = lights.fill.color;
    const auto& gi = ctx.view->_gi;
    u32 off = 0;
    if (ctx.portal_sun.count == 0 && ctx.portal_sun.chains == 0)
        off |= ShaderPortals;
    if (!(lights.sun_shadow_angle > 0.0f))
        off |= ShaderSoftSun;
    if (!ctx.ssr_wanted)
        off |= ShaderScreenReflections;
    if (lights.reflection_probes.empty())
        off |= ShaderReflectionProbes;
    if (!lamps && !listed)
        off |= ShaderLamps;
    if (!ctx.scenes[1] && (ctx.grid_cells > 0 || !listed)) // (the overlay's lights are in the lists)
        off |= ShaderLightLists;
    if (!(length_squared(lights.fill.direction) > 0.0f) || !drawn(lights.fill) ||
        (fill.r <= 0.0f && fill.g <= 0.0f && fill.b <= 0.0f))
        off |= ShaderFill;
    if (!gi.area_resolved || gi.area_emitter_count == 0)
        off |= ShaderAreaLights;
    if (!ctx.surface_only && static_cast<u32>(scene.debug.surface_channel) == 0)
        off |= ShaderChannels;

    constexpr u32 steady = 8;
    constexpr std::size_t most = 8; // (sets in a renderer's life: past them the whole shaders)
    GpuView3D& view = *ctx.view;
    if (view._features_off != off) {
        view._features_off = off;
        view._features_off_for = 0;
    }
    if (++view._features_off_for <= steady)
        return 0;
    if (std::ranges::find(_features_off_seen, off) == _features_off_seen.end()) {
        if (_features_off_seen.size() >= most)
            return 0;
        _features_off_seen.push_back(off);
    }
    return off;
}

bool GpuRenderer3D::main_pass(FrameCtx& ctx) {
    KIN_PROFILE_SCOPE("render3d.main");
    GpuView3D* view = ctx.view;
    RenderDebugStats3D& stats = ctx.stats;
    // The subsurface pass (subsurface_pass): the scattering materials alone, their scattered share of the diffuse
    // light, into _sss_light over the pre-pass's depth; nothing else this pass does (no sky, decals, fog, particles,
    // overlay).
    const bool sss = ctx.subsurface_pass;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    SDL_GPUBuffer* storage = ctx.storage;
    _owner->_pipelines.collect();
    const struct Without { // for this pass's pipelines only
        u32& bits;
        ~Without() { bits = 0; }
    } without{_shader_without = unused_shader_features(ctx)};
    stats.shader_features_off = _shader_without;
    stats.pipelines_pending = static_cast<u32>(_owner->_pipelines.pending());
    // The scene (and its overlay): into the multisampled colour, resolved into
    // what 2D draws, or into the float scene when HDR. With temporal
    // anti-aliasing: one sample, into the float picture the resolve reads.
    // An HDR view holds linear light whatever the 2D pipeline stores.
    SDL_FColor clear = _owner->stored_color(view->_options.background);
    if (view->_hdr || ctx.taa || view->_format == hdr_format) {
        const LinearColor l = to_linear(view->_options.background);
        clear = {l.r, l.g, l.b, l.a};
    }
    clear = {clear.r * clear.a, clear.g * clear.a, clear.b * clear.a, clear.a};
    if (sss)
        clear = {0.0f, 0.0f, 0.0f, 0.0f};
    SDL_GPUTexture* resolved = sss          ? view->_sss_light.handle()
                               : ctx.taa    ? (view->_hdr ? view->_scene.handle() : view->_taa_in.handle())
                               : view->_hdr ? view->_scene.handle()
                                            : view->_resolved->texture().handle();
    SDL_GPUColorTargetInfo colour{};
    colour.clear_color = clear;
    const bool load_surface = ctx.surface_stage == SurfaceStage3D::Transparent;
    colour.load_op = load_surface ? SDL_GPU_LOADOP_LOAD : SDL_GPU_LOADOP_CLEAR;
    colour.cycle = !load_surface; // a frame still reading the last picture keeps it
    if (view->_colour && !ctx.taa && !sss) {
        colour.texture = view->_colour.handle();
        colour.store_op = SDL_GPU_STOREOP_RESOLVE;
        colour.resolve_texture = resolved;
        colour.cycle_resolve_texture = true;
    } else {
        colour.texture = resolved;
        colour.store_op = SDL_GPU_STOREOP_STORE;
    }
    if (!sss) {
        ctx.mesh_coverage = ctx.taa && std::any_of(_order.begin(), _order.end(), [&](u32 index) {
                                return pass_of(_refs[index].draw->material) != Pass::Opaque;
                            });
        ctx.taa_reactive = ctx.taa && (!_particle_batches.empty() || ctx.mesh_coverage);
    }
    // Reverse Z: the far plane.
    const GpuTexture& main_depth = sss                 ? view->_ao_depth
                                   : ctx.surface_depth ? *ctx.surface_depth
                                   : ctx.taa           ? view->_taa_depth
                                                       : view->_depth;
    SDL_GPUDepthStencilTargetInfo depth = depth_target(
        main_depth.handle(),
        ctx.surface_only || ctx.taa_reactive || (ctx.taa && _taa_depth_sampled) ? SDL_GPU_STOREOP_STORE
                                                                                : SDL_GPU_STOREOP_DONT_CARE,
        /*cycle=*/true);
    if (load_surface || sss) {
        depth.load_op = SDL_GPU_LOADOP_LOAD; // (the subsurface pass draws over the pre-pass's: equal depths pass)
        depth.cycle = false;
        if (sss)
            depth.store_op = SDL_GPU_STOREOP_STORE;
    }
    // Or the pre-pass's depth, where it has one alike (a sample a pixel, the view's size, the same format; no overlay,
    // whose depths the main pass puts in a range of their own): the main pass starts from the scene's nearest surfaces,
    // and the fragments they hide fail the depth test before they are shaded. The pre-pass's copies are drawn again
    // over them at the same depths (the vertex shaders' positions are invariant); what it left out (blended, custom,
    // unlit, the overlay) is drawn as before.
    if (!sss && ctx.scene.debug.prepass_depth && ctx.prepass_ran && !ctx.overlaid && main_depth && view->_ao_depth &&
        _ao_depth_format == _depth_format && (ctx.taa || view->_samples <= 1) &&
        main_depth.width() == view->_ao_depth.width() && main_depth.height() == view->_ao_depth.height()) {
        if (SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands)) {
            const SDL_GPUTextureLocation from{.texture = view->_ao_depth.handle()};
            const SDL_GPUTextureLocation to{.texture = main_depth.handle()};
            SDL_CopyGPUTextureToTexture(copy, &from, &to, main_depth.width(), main_depth.height(), 1, /*cycle=*/true);
            SDL_EndGPUCopyPass(copy);
            depth.load_op = SDL_GPU_LOADOP_LOAD;
            depth.cycle = false;
            stats.main_depth_from_prepass = true;
        }
    }

    // With the velocity written here: a second colour target, cleared to no motion as the pre-pass clears it.
    std::array<SDL_GPUColorTargetInfo, 2> targets{colour, SDL_GPUColorTargetInfo{}};
    if (ctx.main_velocity) {
        targets[1].texture = view->_ao_normals.handle();
        targets[1].clear_color = {0.0f, 0.0f, 0.0f, 0.0f};
        targets[1].load_op = SDL_GPU_LOADOP_CLEAR;
        targets[1].store_op = SDL_GPU_STOREOP_STORE;
        targets[1].cycle = true;
    }
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(commands, targets.data(), ctx.main_velocity ? 2 : 1, &depth);
    if (!pass)
        return false;
    ctx.velocity_drawn = ctx.velocity_drawn || ctx.main_velocity;
    // With an overlay, the scene's depths go in [0, 0.9] and the overlay's in
    // [0.9, 1]: nearer (reverse Z) than all of the scene, yet depth-tested
    // against itself, in one pass.
    // Fog (P3a): the scene's block, and for the overlay a block of none (a gun in the hand is not fogged). The block is
    // in slot 2, which a custom shader's parameters use too: it is pushed again before the first fogged draw after a
    // custom one.
    std::array<FogBlockUniforms, 2> fog_blocks{};
    if (ctx.fog) {
        const bool orthographic = ctx.scene.camera.projection == Projection3D::Orthographic;
        fill_fog(fog_blocks[0].fog, ctx.fog_look, ctx.fog_sky, orthographic);
        fog_blocks[0].fog.view[2] = ctx.fog_sun || ctx.fog_volume_sun ? 1.0f : 0.0f;
        fill_atmosphere(fog_blocks[0].sky, ctx.fog_sky, ctx.scene.lights.sun.direction);
        if (fog_blocks[0].fog.colour[3] > 0.5f) {
            // The sky's colour, from the table (made again only when the sky or the sun's height has changed).
            _fog_table.update(ctx.fog_sky, ctx.scene.lights.sun.direction);
            std::memcpy(fog_blocks[0].table, _fog_table.values.data(), sizeof(fog_blocks[0].table));
        }
        stats.fog_applied = true;
    }
    bool fog_bound = false;
    // The light variants' block (P3b): slot 3 after the fog's, else the fog's own slot 2, which a custom shader's
    // parameters take as well (pushed again before the first stock draw after one).
    const u32 lights_slot = ctx.fog ? 3u : 2u;
    bool lights_bound = false;
    // The light grid's buffers, bound with the light variants' samplers (build_light_grid made them).
    const std::array<SDL_GPUBuffer*, 2> grid_buffers{_grid_lights ? _grid_lights->handle() : nullptr,
                                                     _grid_cells ? _grid_cells->handle() : nullptr};
    // The area lights' LTC tables and emitters (kin_area_specular), dummies without.
    const bool area_reflections = view->_gi.area_resolved && view->_gi.area_shading && _area_ltc;
    const std::array<SDL_GPUBuffer*, 2> area_buffers{
        area_reflections ? _area_ltc->handle() : (_area_dummy ? _area_dummy->handle() : nullptr),
        area_reflections ? view->_gi.area_shading->handle() : (_area_dummy ? _area_dummy->handle() : nullptr)};
    bool custom_lights_bound = false;
    const auto begin_scene = [&](u32 s) {
        const f32 lo = s == 0 ? 0.0f : overlay_split, hi = s == 0 && ctx.overlaid ? overlay_split : 1.0f;
        set_viewport(pass, view->extent().x, view->extent().y, lo, hi);
        push_frame_uniforms(ctx, s);
        fog_bound = false;
        lights_bound = false;
        custom_lights_bound = false;
    };
    begin_scene(0);

    // What a draw pushes: the jittered view-projection, and with the velocity the two cameras it is measured between
    // (the pre-pass's, from the same frame: the overlay has its own).
    const auto fill_uniforms = [&](auto& u, u32 s) {
        std::memcpy(u.view_projection, ctx.drawn[s].m, sizeof(u.view_projection));
        put_clip(u.clip, ctx.scenes[s]);
        put_hidden(u.first, ctx.scenes[s]);
        if constexpr (std::is_same_v<std::decay_t<decltype(u)>, VelocityUniforms>) {
            std::memcpy(u.current, ctx.view_projections[s].m, sizeof(u.current));
            std::memcpy(u.prior, (ctx.taa_reset ? ctx.view_projections : view->_taa_prior)[s].m, sizeof(u.prior));
        }
    };
    const auto environment_bindings = environment_maps(ctx);
    const auto reflection_binding = reflection_map(ctx);
    // Prefer the depth/normal-aware reconstruction of half-size AO. Without
    // that optional pipeline the original linear upscale remains available.
    const SDL_GPUTextureSamplerBinding occlusion_binding{
        ctx.occluded ? (view->_ao_upsampled_ready ? view->_ao_upsampled.handle() : view->_ao_raw.handle())
                     : _owner->_white.handle(),
        _owner->_sampler_linear};
    // (The clouds' shadow, when laid, holds the contact shadows' share too.)
    const SDL_GPUTextureSamplerBinding contact_binding{ctx.cloud_shadowed ? view->_cloud_screen.handle()

#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
                                                       : ctx.ray_shadow && ctx.contacted
                                                           ? view->_ray_visibility.handle()
#endif
                                                       : ctx.contacted ? view->_contact_raw.handle()
                                                                       : _owner->_white.handle(),
                                                       _owner->_sampler_linear};
    const SDL_GPUTextureSamplerBinding shadow_binding{ctx.shadows ? ctx.sun_depth->handle() : _no_shadow.handle(),
                                                      _compare_sampler};
    // The light variants' two more maps: the local array and the moon's (the dummy where there is none; never read
    // then).
    const GpuTexture* local_maps = ctx.local_depth                                             ? ctx.local_depth
                                   : ctx.lights_variant && _local_map && !_local_views.empty() ? &_local_map
                                                                                               : nullptr;
    const SDL_GPUTextureSamplerBinding local_binding{local_maps ? local_maps->handle() : _no_shadow.handle(),
                                                     _compare_sampler};
    const SDL_GPUTextureSamplerBinding moon_binding{
        ctx.lights_variant && ctx.moon_cascades > 0 && _moon_map ? _moon_map.handle() : _no_shadow.handle(),
        _compare_sampler};
    const std::array<SDL_GPUTextureSamplerBinding, 3> gi_binding = gi_bindings(*view, ctx.gi_resolved);
    // Baked lighting's pages and probes, in the GI's first two places in its variants (black ones without a bake).
    const GpuBakedLighting3D* baked_textures = ctx.baked ? ctx.baked : _no_baked_lighting.get();
    const std::array<SDL_GPUTextureSamplerBinding, 2> baked_bindings{
        SDL_GPUTextureSamplerBinding{baked_textures ? baked_textures->pages.handle() : _owner->_white.handle(),
                                     _owner->_sampler_linear},
        SDL_GPUTextureSamplerBinding{baked_textures ? baked_textures->probes.handle() : _owner->_white.handle(),
                                     _owner->_sampler_linear}};
    SDL_GPUBuffer* cluster_index = cluster_index_buffer();
    DrawBinder binder{pass};
    // The textures bound (the material's five), to bind again only when they change.
    using Textures = std::array<const ITextureBackend*, 6>; // the five maps, then the graph maps
    Textures unbound;
    unbound.fill(reinterpret_cast<const ITextureBackend*>(1)); // none yet
    Textures bound_textures = unbound;
    const GpuMaterialInputs3D* bound_inputs = nullptr;
    std::pair<Wrap3D, Wrap3D> bound_wrap{};
    decltype(Material3D::texture_samplers) bound_sampling{};
    u32 bound_binding = ~0u;
    SDL_GPUBuffer* bound_draw_materials = nullptr;
    // What each fragment storage slot holds (to bind the screen-space reflections, the light variants' last, only when
    // a slot's content changed).
    std::array<SDL_GPUBuffer*, 8> fragment_storage{};
    SDL_GPUBuffer* const ssr_buffer =
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
        ctx.stats.ray_glossy_active ? view->_glossy_previous->handle() :
#endif
        ctx.ssr && view->_ssr_buffer ? view->_ssr_buffer->handle()
                                     : (_ssr_dummy ? _ssr_dummy->handle() : nullptr);
    bool material_slot_ready = false;
    u32 current_scene = 0;
    // The sky: after the scene's opaque meshes (their depth is in, so the triangle at the far plane shades only what is
    // left), before its blended and additive ones and the overlay. It binds a pipeline of its own: what the binder
    // and the texture cache remember is forgotten. Then the volume's fog light (Fog3D::volumetric), added over what is
    // drawn so far: a blended surface drawn after dims it by its own opacity as it dims what is behind it.
    const bool fog_in_pass = ctx.fog_volume && !ctx.main_velocity && !sss;
    bool sky_done = sss || (!ctx.sky_pass && !fog_in_pass && !ctx.clouds);
    // The decals: after the scene's opaque meshes too, before the sky (which leaves the pixels they cover alone).
    bool decals_done = sss || !ctx.decals || !ctx.prepass_ran;
    // Subsurface scattering's spread light, added after the opaque meshes and their decals, before the sky, the fog's
    // light, the overlay and the blended meshes (which cover or dim it as the rest).
    bool scattered_done = ctx.subsurface_mode != 1 || !ctx.sss_scattered;
    const auto sky_now = [&] {
        sky_done = true;
        if (ctx.sky_pass) {
            draw_sky(ctx, pass, ctx.main_velocity ? 1u : 0u);
            stats.sky_drawn = true;
        }
        if (ctx.clouds) {
            // Over the sky and what lies farther than them, before the volume's fog light (the air nearer) and the
            // blended meshes.
            clouds_apply(ctx, pass, main_depth.format(), ctx.taa ? hdr_format : view->_format,
                         ctx.taa ? 1u : view->_samples, ctx.main_velocity);
            fog_bound = false;
        }
        if (fog_in_pass) {
            // What is drawn after (blended and additive meshes) adds the air in front of it (kin_fog_apply): the fog
            // block's view.w, the volume's depth (negative: it holds the sun's).
            fog_blocks[0].fog.view[3] = (ctx.fog_volume_sun ? -1.0f : 1.0f) * ctx.fog_volume_uniforms.forward[3];
            fog_bound = false;
            ctx.fog_volume_applied = fog_volume_apply(
                ctx, pass, main_depth.format(), ctx.taa ? hdr_format : view->_format, ctx.taa ? 1u : view->_samples);
        }
        // The sky uses fragment slots 0/1 too. A blended draw can follow it
        // in the same scene, so restore the mesh frame before that draw.
        push_frame_uniforms(ctx, current_scene);
        binder.reset();
        bound_textures = unbound;
        bound_binding = ~0u;
        bound_draw_materials = nullptr;
        fragment_storage = {};
    };
    const auto decals_now = [&] {
        if (!decals_done) {
            decals_done = true;
            draw_decals(ctx, pass,
                        {SDL_GPUTextureSamplerBinding{}, shadow_binding, SDL_GPUTextureSamplerBinding{},
                         SDL_GPUTextureSamplerBinding{}, SDL_GPUTextureSamplerBinding{}, SDL_GPUTextureSamplerBinding{},
                         environment_bindings[0], environment_bindings[1], occlusion_binding, contact_binding,
                         local_binding, moon_binding});
            // Their pipeline, samplers and fragment slots 1 to 3 (slot 0, the frame's, is the scene's still).
            binder.reset();
            bound_textures = unbound;
            bound_binding = ~0u;
            bound_draw_materials = nullptr;
            bound_inputs = nullptr;
            material_slot_ready = false;
            fog_bound = false;
            lights_bound = false;
            custom_lights_bound = false;
        }
    };
    const auto opaque_done = [&] {
        decals_now();
        if (!scattered_done) {
            scattered_done = true;
            stats.subsurface_combined =
                subsurface_combine(ctx, pass, main_depth.format(), ctx.taa ? hdr_format : view->_format,
                                   ctx.taa ? 1u : view->_samples)
                    ? 1u
                    : 0u;
            // Its pipeline and sampler: the meshes' are bound again.
            push_frame_uniforms(ctx, current_scene);
            binder.reset();
            bound_textures = unbound;
            bound_binding = ~0u;
            bound_draw_materials = nullptr;
            bound_inputs = nullptr;
            fragment_storage = {};
            material_slot_ready = false;
            fog_bound = false;
            lights_bound = false;
            custom_lights_bound = false;
        }
        if (!sky_done)
            sky_now();
    };
    const auto draw_all = [&](auto& draw_uniforms) {
        fill_uniforms(draw_uniforms, 0);
        const std::array<SDL_GPUBuffer*, 2> buffers{storage, ctx.previous_storage};
        for (const MainItem& item : _main_order) {
            if (sss && (item.particle || item.transparent || item.materials))
                continue;
            if (item.particle) {
                opaque_done();
                if (item.ref == ~0u)
                    draw_particle_composition(ctx, pass, false, item.first);
                else
                    draw_particles(ctx, pass, false, item.ref, item.first, item.count);
                binder.reset();
                bound_textures = unbound;
                bound_binding = ~0u;
                bound_draw_materials = nullptr;
                fragment_storage = {};
                bound_inputs = nullptr;
                begin_scene(current_scene);
                fill_uniforms(draw_uniforms, current_scene);
                continue;
            }
            const DrawRef& ref = _refs[item.ref];
            const Material3D& material = ref.draw->material;
            if (sss && (ref.scene != 0 || !subsurface_material(material)))
                continue;
            if (!(sky_done && decals_done && scattered_done) && (ref.scene != 0 || pass_of(material) != Pass::Opaque)) {
                opaque_done();
            } else if (!decals_done && !material.receives_decals) {
                decals_now(); // (the meshes that do not receive them come last among the world's opaque ones)
            }
            if (ref.scene != current_scene) {
                // The fog's sunlight is the world's air's, up to what the pre-pass drew: added before the overlay,
                // which is in front of it all.
                if (ref.scene != 0 && ctx.fog_sun && !ctx.fog_sun_applied && !sss) {
                    ctx.fog_sun_applied =
                        fog_sun_apply(ctx, pass, main_depth.format(), ctx.taa ? hdr_format : view->_format,
                                      ctx.taa ? 1u : view->_samples);
                    binder.reset();
                    bound_textures = unbound;
                    bound_binding = ~0u;
                    bound_draw_materials = nullptr;
                    bound_inputs = nullptr;
                    fragment_storage = {};
                    material_slot_ready = false;
                }
                current_scene = ref.scene;
                begin_scene(current_scene);
                fill_uniforms(draw_uniforms, current_scene);
            }
            // (The subsurface pass's pipelines are for its own target: not the main pass's cached commands.)
            const auto* command = sss ? nullptr : main_command(ctx, item.ref, item.materials);
            const auto selection =
                command ? command->selection
                        : material_pipeline(material, ref.skinned, ctx.taa, ctx.main_velocity, ctx.fog, ref.mesh);
            const auto* custom = selection.custom;
            if (ref.skinned && (!ctx.joints || !ctx.joint_offsets)) {
                continue;
            }
            const Unlit unlit = selection.unlit;
            const bool indexed = ref.retained != ~0u || item.streamed_batch;
            SDL_GPUGraphicsPipeline* p =
                command
                    ? command->pipeline
                    : pipeline(MeshPipelineRequest{sss || ctx.taa ? hdr_format : view->_format,
                                                   sss || ctx.taa ? 1u : view->_samples, selection, ctx.main_velocity,
                                                   ref.skinned, ctx.fog && !custom, ctx.lights_variant && !custom,
                                                   indexed, item.materials, baked_variant(ctx, ref)});
            if (!p) {
                continue;
            }
            const bool lit_variant = ctx.lights_variant && !custom && unlit == Unlit::Off;
            // The velocity variant also has last frame's matrices, and the joints of the frame before with where each
            // copy's start.
            const bool skinned_velocity = ref.skinned && ctx.main_velocity && !custom;
            if (skinned_velocity && !(ctx.previous_joints && ctx.previous_joint_offsets)) {
                continue;
            }
            const std::array<SDL_GPUBuffer*, 6> skinned_buffers{storage, ctx.joints, ctx.joint_offsets,
                                                                nullptr, nullptr,    nullptr};
            const std::array<SDL_GPUBuffer*, 6> skinned_velocity_buffers{
                storage,           ctx.previous_storage, ctx.joints,
                ctx.joint_offsets, ctx.previous_joints,  ctx.previous_joint_offsets};
            const Textures textures =
                command
                    ? _draw_bindings[command->binding].textures
                    : Textures{material.texture.backend().get(),          material.metallic_roughness.backend().get(),
                               material.normal.backend().get(),           material.occlusion.backend().get(),
                               material.emissive_texture.backend().get(), material.graph_maps.backend().get()};
            // (Its velocity variant, TAA with no pre-pass: then the table's rows of the frame before.)
            const bool indexed_velocity = indexed && ctx.main_velocity && !custom;
            const std::array<SDL_GPUBuffer*, 3> indexed_buffers{
                ref.retained != ~0u ? _retained[ref.retained].buffer->handle() : storage,
                item.materials || item.streamed_batch ? _main_draw_indices->handle()
                : _retained_indices                   ? _retained_indices->handle()
                                                      : nullptr,
                item.streamed_batch                                    ? ctx.previous_storage
                : indexed_velocity && _retained[ref.retained].previous ? _retained[ref.retained].previous->handle()
                                                                       : nullptr};
            if (indexed_velocity && !indexed_buffers[2])
                continue;
            // Baked lighting: a lightmapped draw's placements follow its other vertex storage buffers.
            const BakedVariant baked = baked_variant(ctx, ref);
            const bool lightmapped = baked == BakedVariant::Lightmap;
            SDL_GPUBuffer* const* vertex_storage = indexed            ? indexed_buffers.data()
                                                   : skinned_velocity ? skinned_velocity_buffers.data()
                                                   : ref.skinned      ? skinned_buffers.data()
                                                                      : buffers.data();
            u32 vertex_storage_count = indexed                        ? (indexed_velocity ? 3u : 2u)
                                       : skinned_velocity             ? 6
                                       : ref.skinned                  ? 3
                                       : ctx.main_velocity && !custom ? 2
                                                                      : 1;
            std::array<SDL_GPUBuffer*, 4> lightmap_storage{};
            if (lightmapped) {
                std::copy_n(vertex_storage, vertex_storage_count, lightmap_storage.begin());
                lightmap_storage[vertex_storage_count] = ctx.baked->placements.handle();
                vertex_storage = lightmap_storage.data();
                ++vertex_storage_count;
            }
            if (binder.bind_pipeline(p, vertex_storage, vertex_storage_count)) {
                bound_textures = unbound;
                bound_inputs = nullptr;
                bound_binding = ~0u;
                bound_draw_materials = nullptr;
                fragment_storage = {};
            }
            const std::pair<Wrap3D, Wrap3D> wrap{material.wrap_u, material.wrap_v};
            if (command
                    ? command->binding != bound_binding
                    : textures != bound_textures || wrap != bound_wrap || bound_sampling != material.texture_samplers) {
                if (unlit == Unlit::Textured) {
                    const auto base = texture_binding(material.texture, material.wrap_u, material.wrap_v,
                                                      material.texture_samplers[0]);
                    SDL_BindGPUFragmentSamplers(pass, 0, &base, 1);
                } else if (unlit == Unlit::Off) {
                    const std::array<SDL_GPUTextureSamplerBinding, 15> samplers{
                        texture_binding(material.texture, material.wrap_u, material.wrap_v,
                                        material.texture_samplers[0]),
                        shadow_binding,
                        texture_binding(material.metallic_roughness, material.wrap_u, material.wrap_v,
                                        material.texture_samplers[1]),
                        texture_binding(material.normal, material.wrap_u, material.wrap_v,
                                        material.texture_samplers[2]),
                        texture_binding(material.occlusion, material.wrap_u, material.wrap_v,
                                        material.texture_samplers[3]),
                        texture_binding(material.emissive_texture, material.wrap_u, material.wrap_v,
                                        material.texture_samplers[4]),
                        lit_variant && !custom ? reflection_binding : environment_bindings[0],
                        environment_bindings[1],
                        occlusion_binding,
                        contact_binding,
                        local_binding,
                        moon_binding,
                        baked != BakedVariant::Off ? baked_bindings[0] : gi_binding[0],
                        baked != BakedVariant::Off ? baked_bindings[1] : gi_binding[1],
                        gi_binding[2]};
                    // Custom shaders have twelve; the stock light variants fifteen (global illumination's light and
                    // coverage).
                    SDL_BindGPUFragmentSamplers(pass, 0, samplers.data(), custom ? 12u : lit_variant ? 15u : 10u);
                    // A custom shader reading the bake (KIN_BAKED_LIGHT): its pages and probes after kin's twelve
                    // (black ones without a bake: never read then).
                    if (custom && custom->baked)
                        SDL_BindGPUFragmentSamplers(pass, 12, baked_bindings.data(), 2);
                    if (selection.surface && selection.surface->graph_maps) { // the sampler after those
                        const Texture& maps = material.graph_maps ? material.graph_maps : _white_maps;
                        _owner->retain(maps);
                        const auto binding = texture_binding(maps, Wrap3D::Repeat, Wrap3D::Repeat, TextureSampler3D{});
                        SDL_BindGPUFragmentSamplers(pass, lit_variant ? 15u : 10u, &binding, 1);
                    }
                    // A fog variant's fog volume, after those (a surface shader made before it has none).
                    if (ctx.fog && !custom &&
                        (!selection.surface ||
                         (lit_variant ? selection.surface->fog_volume_lit : selection.surface->fog_volume))) {
                        const SDL_GPUTextureSamplerBinding volume{ctx.fog_volume ? view->_fog_volume_sum.handle()
                                                                                 : _no_fog_volume.handle(),
                                                                  _owner->_sampler_linear};
                        SDL_BindGPUFragmentSamplers(
                            pass, (lit_variant ? 15u : 10u) + u32(selection.surface && selection.surface->graph_maps),
                            &volume, 1);
                    }
                    if (lit_variant) {
                        SDL_BindGPUFragmentStorageBuffers(pass, 0, grid_buffers.data(), 2);
                        SDL_BindGPUFragmentStorageBuffers(pass, 2, area_buffers.data(), 2);
                        fragment_storage[0] = grid_buffers[0];
                        fragment_storage[1] = grid_buffers[1];
                        fragment_storage[2] = area_buffers[0];
                        fragment_storage[3] = area_buffers[1];
                    }
                }
                bound_textures = textures;
                bound_wrap = wrap;
                bound_sampling = material.texture_samplers;
                bound_binding = command ? command->binding : ~0u;
            }
            if (selection.surface && !custom)
                bind_offset(commands, pass, material, ref.skinned); // (a moving surface's: each draw its own values)
            if (item.materials) {
                const auto& table = _draw_material_tables[_draw_material_slots[ref.scene]];
                SDL_GPUBuffer* buffer = table.buffer->handle();
                if (buffer != bound_draw_materials) {
                    SDL_BindGPUFragmentStorageBuffers(pass, lit_variant ? 4 : 0, &buffer, 1);
                    fragment_storage[lit_variant ? 4 : 0] = buffer;
                    bound_draw_materials = buffer;
                }
                if (selection.surface && table.surface) { // (its parameters, after the records)
                    SDL_GPUBuffer* params = table.surface->handle();
                    SDL_BindGPUFragmentStorageBuffers(pass, lit_variant ? 5 : 1, &params, 1);
                    fragment_storage[lit_variant ? 5 : 1] = params;
                }
            }
            // The screen-space reflections: the light variants' last storage buffer, after the draw materials' (and a
            // merged surface's parameters) where those are there.
            if (lit_variant && ssr_buffer) {
                const u32 slot = item.materials ? (selection.surface ? 6u : 5u) : 4u;
                if (fragment_storage[slot] != ssr_buffer) {
                    SDL_BindGPUFragmentStorageBuffers(pass, slot, &ssr_buffer, 1);
                    fragment_storage[slot] = ssr_buffer;
                }
            }
            // The stock baked variants' copies' probe light (KinProbeCopies), after the reflections.
            if (lit_variant && baked != BakedVariant::Off && !selection.surface) {
                const u32 slot = item.materials ? 6u : 5u;
                SDL_GPUBuffer* copies = probe_copies_for(ctx, ref);
                if (copies && fragment_storage[slot] != copies) {
                    SDL_BindGPUFragmentStorageBuffers(pass, slot, &copies, 1);
                    fragment_storage[slot] = copies;
                }
            }
            if (custom)
                if (const auto* inputs = dynamic_cast<const GpuMaterialInputs3D*>(material.inputs.backend().get());
                    inputs && inputs != bound_inputs) {
                    std::array<SDL_GPUTextureSamplerBinding, 4> extra{};
                    for (u32 i = 0; i < inputs->input_textures.size(); ++i) {
                        const auto& texture = inputs->input_textures[i];
                        const auto* gpu = static_cast<const GpuTextureBackend*>(texture.backend().get());
                        _owner->retain(texture);
                        gpu->mark_material_read(_owner->_frame_serial);
                        extra[i] = {gpu->texture().handle(), custom->textures[i].comparison ? _compare_sampler
                                                             : texture.format() == TextureFormat::Rgba8 ||
                                                                     texture_format_compressed(texture.format())
                                                                 ? _owner->sampler_for(*gpu)
                                                                 : _owner->_sampler_nearest};
                    }
                    if (!inputs->input_textures.empty())
                        SDL_BindGPUFragmentSamplers(pass, custom->first_input, extra.data(),
                                                    static_cast<u32>(inputs->input_textures.size()));
                    std::array<SDL_GPUBuffer*, 8> storage_inputs{};
                    for (u32 i = 0; i < inputs->input_buffers.size(); ++i) {
                        const auto& buffer = inputs->input_buffers[i];
                        const auto* gpu = static_cast<const GpuDataBuffer*>(buffer.backend().get());
                        gpu->mark_used(_owner->_frame_serial);
                        gpu->mark_material_read(_owner->_frame_serial);
                        _owner->_retained_buffers.push_back(buffer.backend());
                        storage_inputs[i] = gpu->buffer().handle();
                    }
                    if (!inputs->input_buffers.empty()) {
                        SDL_BindGPUFragmentStorageBuffers(pass, 0, storage_inputs.data(),
                                                          static_cast<u32>(inputs->input_buffers.size()));
                        for (std::size_t i = 0; i < inputs->input_buffers.size() && i < fragment_storage.size(); ++i)
                            fragment_storage[i] = storage_inputs[i];
                    }
                    bound_inputs = inputs;
                }
            if (ref.clustered && !cluster_index) {
                continue;
            }
            binder.bind_mesh(ref.mesh, ref.clustered ? cluster_index : nullptr);
            if (ref.skinned) {
                binder.bind_skin(ref.mesh);
            } else if (lightmapped) {
                binder.bind_lightmap_uv(ref.mesh);
            }
            if (selection.surface) {
                // A surface shader's block is the stock one with its parameters after it.
                SurfaceMaterialUniforms m{material_uniforms(material, unlit), {}, {}, {}};
                std::memcpy(m.surface, material.shader_params.data(), sizeof(m.surface));
                if (ctx.subsurface_mode != 0 && !item.materials && subsurface_material(material))
                    subsurface_uniforms(ctx.sss_profiles, ctx.sss_profile_count, material, m.subsurface,
                                        m.subsurface_radius);
                SDL_PushGPUFragmentUniformData(commands, 1, &m, sizeof(m));
                material_slot_ready = false;
            } else if (!item.materials || !material_slot_ready) {
                StockMaterialUniforms m{command ? command->uniforms : material_uniforms(material, unlit), {}, {}};
                // Subsurface scattering's share and profile (kin_subsurface_keep), where it is split this render.
                if (ctx.subsurface_mode != 0 && !item.materials && subsurface_material(material))
                    subsurface_uniforms(ctx.sss_profiles, ctx.sss_profile_count, material, m.subsurface,
                                        m.subsurface_radius);
                // Batched variants don't read slot 1, but SDL's uniform slot
                // layout still includes it before fog/local-light slots.
                SDL_PushGPUFragmentUniformData(commands, 1, &m, sizeof(m));
                material_slot_ready = true;
            }
            if (custom) {
                CustomFogUniforms custom_data;
                std::memcpy(custom_data.custom.values, material.shader_params.data(), sizeof(CustomUniforms));
                const bool fogged_custom = ctx.fog && current_scene == 0;
                if (fogged_custom) {
                    custom_data.fog = fog_blocks[current_scene];
                    custom_data.fog.fog.view[1] = 1.0f;
                } else {
                    custom_data.fog.fog = {};
                }
                SDL_PushGPUFragmentUniformData(commands, 2, &custom_data,
                                               fogged_custom ? sizeof(custom_data)
                                                             : sizeof(CustomUniforms) + sizeof(FogParamUniforms));
                if (!custom_lights_bound) {
                    push_local_lights(ctx, current_scene, 3);
                    custom_lights_bound = true;
                }
                fog_bound = false;
                // Stock fog+lights also uses slot 3; without fog, stock lights
                // uses slot 2, which the custom parameter/fog block replaced.
                lights_bound = ctx.fog;
            } else if (ctx.fog && !fog_bound) {
                SDL_PushGPUFragmentUniformData(commands, 2, &fog_blocks[current_scene], sizeof(FogBlockUniforms));
                fog_bound = true;
            }
            if (lit_variant && !lights_bound) {
                push_local_lights(ctx, current_scene, lights_slot);
                lights_bound = true;
            }
            // A clustered mesh: a draw for each copy, over its run of the frame's compacted indices.
            if (ref.clustered && _gc.active) {
                stats.triangles_complete = false;
                // With Lod3D::occlusion the camera's clusters are in two index buffers: those drawn before the pyramid,
                // and the rest.
                for (u32 set = 0; set < (_gc.occlusion ? 2u : 1u); ++set) {
                    binder.bind_mesh(ref.mesh, cluster_index_buffer(set));
                    draw_cluster_indirect(ref, commands, pass, draw_uniforms, 0, set);
                    ++stats.draws;
                    stats.unlit_draws += unlit != Unlit::Off ? 1u : 0u;
                    stats.unlit_textured_draws += unlit == Unlit::Textured ? 1u : 0u;
                }
                stats.instances += ref.level_seen[0];
                continue;
            }
            if (ref.clustered) {
                for (u32 n = 0; n < ref.level_seen[0]; ++n) {
                    const u32 slot = ref.level_first[0] + n;
                    const ClusterRun run = _cluster_runs[slot][0];
                    if (run.count == 0) {
                        continue;
                    }
                    draw_uniforms.first[0] = slot;
                    SDL_PushGPUVertexUniformData(commands, 0, &draw_uniforms, sizeof(draw_uniforms));
                    (void)binder.draw(run.count, 1, run.first);
                    ++stats.draws;
                    stats.unlit_draws += unlit != Unlit::Off ? 1u : 0u;
                    stats.unlit_textured_draws += unlit == Unlit::Textured ? 1u : 0u;
                    ++stats.instances;
                    stats.triangles += run.count / 3;
                }
                continue;
            }
            // A draw for each level of detail the copies are at (the one, without).
            for (u32 l = 0; l < ref.levels; ++l) {
                const bool range = item.transparent || item.materials || item.streamed_batch;
                const u32 count = range ? item.count : ref.level_seen[l];
                if (count == 0) {
                    continue;
                }
                const GpuMesh3D::Level& level = ref.mesh->levels[l];
                draw_uniforms.first[0] = range ? item.first : ref.level_first[l];
                SDL_PushGPUVertexUniformData(commands, 0, &draw_uniforms, sizeof(draw_uniforms));
                (void)binder.draw(level.index_count, count, level.first_index);
                ++stats.draws;
                stats.main_batched_draws += item.materials || item.streamed_batch;
                stats.unlit_draws += unlit != Unlit::Off ? 1u : 0u;
                stats.unlit_textured_draws += unlit == Unlit::Textured ? 1u : 0u;
                stats.skinned_draws += ref.skinned ? 1u : 0u;
                stats.instances += count;
                stats.triangles += static_cast<u64>(level.index_count / 3) * count;
            }
        }
    };
    if (ctx.main_velocity) {
        VelocityUniforms velocity_uniforms{};
        draw_all(velocity_uniforms);
    } else {
        DrawUniforms draw_uniforms{};
        draw_all(draw_uniforms);
    }
    opaque_done(); // nothing but opaque meshes (or none) in the scene
    if (!sss && ctx.gi && ctx.scene.debug.gi_view != GiView3D::Off) {
        // The GI scene instead of the picture (RenderDebugOptions3D::gi_view).
        draw_gi_view(commands, pass, *view, ctx.scene, ctx.drawn[0], ctx.taa ? hdr_format : view->_format,
                     ctx.taa ? 1u : view->_samples, ctx.main_velocity ? hdr_format : SDL_GPU_TEXTUREFORMAT_INVALID,
                     !ctx.taa && view->_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
    }
    SDL_EndGPURenderPass(pass);
    if (!sss && ctx.taa_reactive && !reactive_pass(ctx)) {
        // The colour pass is complete. Show it and reset temporal history;
        // an unavailable optional coverage pass must not drop the frame.
        ctx.velocity_drawn = false;
        ctx.taa_reset = true;
        view->_taa_valid = false;
        view->_taa_coverage_key = 0;
    }
    return true;
}

void GpuRenderer3D::pick_pass(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    SDL_GPUBuffer* storage = ctx.storage;
    // What is under each pixel: the scene's opaque and alpha meshes (not its
    // wireframes, glows or overlay) again, writing position and id.
    if (view->_pick) {
        SDL_GPUColorTargetInfo target{};
        target.texture = view->_pick.handle();
        target.clear_color = {0.0f, 0.0f, 0.0f, 0.0f}; // id 0: nothing
        target.load_op = SDL_GPU_LOADOP_CLEAR;
        target.store_op = SDL_GPU_STOREOP_STORE;
        target.cycle = true;
        const SDL_GPUDepthStencilTargetInfo pick_depth =
            depth_target(view->_pick_depth.handle(), SDL_GPU_STOREOP_DONT_CARE, /*cycle=*/true);
        if (SDL_GPURenderPass* picking = SDL_BeginGPURenderPass(commands, &target, 1, &pick_depth)) {
            set_viewport(picking, view->size().x, view->size().y);
            DrawUniforms u{};
            std::memcpy(u.view_projection, ctx.view_projections[0].m, sizeof(u.view_projection));
            put_clip(u.clip, ctx.scenes[0]);
            put_hidden(u.first, ctx.scenes[0]);
            SDL_GPUBuffer* cluster_index = cluster_index_buffer();
            DrawBinder binder{picking};
            for (const u32 index : _order) {
                const DrawRef& ref = _refs[index];
                const Pass kind = pass_of(ref.draw->material);
                if (ref.scene != 0 || (kind != Pass::Opaque && kind != Pass::Alpha)) {
                    continue;
                }
                if (ref.skinned && (!ctx.joints || !ctx.joint_offsets)) {
                    continue;
                }
                const Material3D& picked = ref.draw->material;
                const bool cutout = picked.blend == Blend3D::Mask;
                SDL_GPUGraphicsPipeline* p =
                    pipeline(pick_format, 1, !picked.double_sided, Pass::Pick, cutout, nullptr, false, ref.skinned,
                             false, false, Unlit::Off, ref.retained != ~0u, pass_surface(picked));
                if (!p) {
                    continue;
                }
                const std::array<SDL_GPUBuffer*, 3> skinned_buffers{storage, ctx.joints, ctx.joint_offsets};
                const std::array<SDL_GPUBuffer*, 2> retained_buffers{
                    ref.retained != ~0u ? _retained[ref.retained].buffer->handle() : nullptr,
                    _retained_indices ? _retained_indices->handle() : nullptr};
                binder.bind_pipeline(p,
                                     ref.retained != ~0u ? retained_buffers.data()
                                     : ref.skinned       ? skinned_buffers.data()
                                                         : &storage,
                                     ref.retained != ~0u ? 2
                                     : ref.skinned       ? 3
                                                         : 1);
                if (ref.clustered && !cluster_index) {
                    continue;
                }
                binder.bind_mesh(ref.mesh, ref.clustered ? cluster_index : nullptr);
                if (ref.skinned) {
                    binder.bind_skin(ref.mesh);
                }
                if (cutout) {
                    bind_cutout(commands, picking, picked);
                }
                bind_offset(commands, picking, picked, ref.skinned);
                if (ref.clustered) {
                    draw_cluster_copies(ref, commands, picking, binder, u, nullptr);
                    continue;
                }
                for (u32 l = 0; l < ref.levels; ++l) {
                    if (ref.level_seen[l] == 0) {
                        continue;
                    }
                    u.first[0] = ref.level_first[l];
                    SDL_PushGPUVertexUniformData(commands, 0, &u, sizeof(u));
                    (void)binder.draw(ref.mesh->levels[l].index_count, ref.level_seen[l],
                                      ref.mesh->levels[l].first_index);
                }
            }
            SDL_EndGPURenderPass(picking);
            view->_pick_valid = true;
        }
    }
}

bool GpuRenderer3D::render_visibility(const VisibilityTargets3D& targets, IPreparedSceneBackend3D& input,
                                      const VisibilityOptions3D& options, RenderDebugStats3D& stats) {
    auto* prepared = dynamic_cast<GpuPreparedScene3D*>(&input);
    if (!prepared || prepared->owner != this || !prepared->valid() || !_capabilities.visibility_pass)
        return false;
    const auto* depth = dynamic_cast<const GpuTextureBackend*>(targets.depth.backend().get());
    const auto* mask = dynamic_cast<const GpuTextureBackend*>(targets.mask.backend().get());
    const auto valid = [&](const GpuTextureBackend* t, SDL_GPUTextureFormat format, SDL_GPUTextureUsageFlags usage) {
        return t && t->texture() && t->texture().belongs_to(_device->handle()) && t->texture().format() == format &&
               (t->texture().usage() & usage) == usage;
    };
    if (targets.depth.array_layers() || targets.mask.array_layers() ||
        !valid(depth, SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
               SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER) ||
        !valid(mask, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
               SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER) ||
        depth->size() != mask->size())
        return false;
    const auto& camera = prepared->sources[0].scene->camera;
    if (!(camera.z_near > 0) || !(camera.z_far > camera.z_near))
        return false;
    const auto projection = camera.view_projection(f32(depth->size().x) / f32(depth->size().y));
    for (const auto value : projection.m)
        if (!std::isfinite(value))
            return false;
    for (const auto& draw : prepared->sources[0].scene->draws()) {
        if (draw.material.blend != Blend3D::Mask || !draw.material.texture)
            continue;
        const auto& source = draw.material.texture;
        const auto* texture = dynamic_cast<const GpuTextureBackend*>(source.backend().get());
        if (source == targets.mask || source == targets.depth || !texture ||
            !texture->texture().belongs_to(_device->handle()) || source.array_layers())
            return false;
    }
    const auto waits = _device->idle_waits();
    const auto pipelines = _owner->_pipelines.size();
    collect_mesh_buffers();
    GpuView3D scratch;
    scratch._size = depth->size();
    FrameCtx ctx{&scratch, *prepared->sources[0].scene, stats};
    ctx.prepared = prepared;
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
    _owner->retain(targets.mask);
    cluster_pass_gpu(ctx, 0);
    SDL_GPUColorTargetInfo colour{};
    colour.texture = mask->texture().handle();
    colour.load_op = SDL_GPU_LOADOP_CLEAR;
    colour.store_op = SDL_GPU_STOREOP_STORE;
    colour.cycle = true;
    const auto depth_info = depth_target(depth->texture().handle(), SDL_GPU_STOREOP_STORE, true);
    bool complete = false;
    if (auto* picking = SDL_BeginGPURenderPass(ctx.commands, &colour, 1, &depth_info)) {
        complete = true;
        auto* commands = ctx.commands;
        auto* storage = ctx.storage;
        auto* cluster_index = cluster_index_buffer();
        set_viewport(picking, scratch._size.x, scratch._size.y);
        DrawUniforms u{};
        std::memcpy(u.view_projection, ctx.view_projections[0].m, sizeof(u.view_projection));
        put_clip(u.clip, ctx.scene.camera);
        put_hidden(u.first, ctx.scene.camera);
        const u32 ids[4] = {options.target_id, options.ignored_id.value_or(0), options.ignored_id ? 1u : 0u, 0};
        SDL_PushGPUFragmentUniformData(commands, 1, ids, sizeof(ids));
        DrawBinder binder{picking};
        for (const u32 index : _order) {
            const DrawRef& ref = _refs[index];
            const Pass kind = pass_of(ref.draw->material);
            if (ref.scene != 0 || kind != Pass::Opaque) {
                continue;
            }
            if (std::none_of(ref.level_seen, ref.level_seen + ref.levels, [](u32 count) { return count != 0; }))
                continue;
            if (!storage || (ref.skinned && (!ctx.joints || !ctx.joint_offsets))) {
                complete = false;
                break;
            }
            const Material3D& picked = ref.draw->material;
            const bool cutout = picked.blend == Blend3D::Mask;
            SDL_GPUGraphicsPipeline* p = pipeline(SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, 1, !picked.double_sided,
                                                  Pass::Visibility, cutout, nullptr, false, ref.skinned, false, false,
                                                  Unlit::Off, ref.retained != ~0u, pass_surface(picked));
            if (!p) {
                complete = false;
                break;
            }
            const std::array<SDL_GPUBuffer*, 3> skinned_buffers{storage, ctx.joints, ctx.joint_offsets};
            const std::array<SDL_GPUBuffer*, 2> retained_buffers{
                ref.retained != ~0u ? _retained[ref.retained].buffer->handle() : nullptr,
                _retained_indices ? _retained_indices->handle() : nullptr};
            binder.bind_pipeline(p,
                                 ref.retained != ~0u ? retained_buffers.data()
                                 : ref.skinned       ? skinned_buffers.data()
                                                     : &storage,
                                 ref.retained != ~0u ? 2
                                 : ref.skinned       ? 3
                                                     : 1);
            if (ref.clustered && !cluster_index) {
                complete = false;
                break;
            }
            binder.bind_mesh(ref.mesh, ref.clustered ? cluster_index : nullptr);
            if (ref.skinned) {
                binder.bind_skin(ref.mesh);
            }
            if (cutout) {
                bind_cutout(commands, picking, picked);
            }
            bind_offset(commands, picking, picked, ref.skinned);
            if (ref.clustered) {
                RenderDebugStats3D drawn{};
                draw_cluster_copies(ref, commands, picking, binder, u, &drawn);
                stats.visibility_draws += drawn.ao_draws;
                stats.visibility_instances += drawn.ao_instances;
                continue;
            }
            for (u32 l = 0; l < ref.levels; ++l) {
                if (ref.level_seen[l] == 0) {
                    continue;
                }
                u.first[0] = ref.level_first[l];
                SDL_PushGPUVertexUniformData(commands, 0, &u, sizeof(u));
                binder.draw(ref.mesh->levels[l].index_count, ref.level_seen[l], ref.mesh->levels[l].first_index);
                ++stats.visibility_draws;
                stats.visibility_instances += ref.level_seen[l];
            }
        }
        SDL_EndGPURenderPass(picking);
        mask->bump_version();
        depth->bump_version();
    }
    resume_2d();
    stats.pipelines_made = static_cast<u32>(_owner->_pipelines.size() - pipelines);
    stats.device_waits = static_cast<u32>(_device->idle_waits() - waits);
    return complete;
}

} // namespace kin::gpu
