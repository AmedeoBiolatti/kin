#include "gpu_temporal3d.hpp"

#include "gpu_device.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_material3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"
#include "gpu_visibility3d.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <kin/core/jobs.hpp>
#include <kin/platform/log.hpp>
#include <kin/render3d/taa3d.hpp>
#include <limits>
#include <unordered_map>
#include <utility>

namespace kin::gpu {

namespace {

// taa.comp's.
struct TaaUniforms {
    f32 sizes[4];  // the picture's width and height, and 1 over them
    f32 params[4]; // history weight, 1 when there is no history, 1 to sharpen, sharpness
    f32 jitter[4]; // this frame's offset in pixels
    f32 depth[4];  // x: 1 when the main pass's depth is bound (the nearest surface's velocity is taken at edges);
                   // y: where the overlay's slice of it starts (2: no overlay); z: 1 when the sharpening follows (the
                   // resolve keeps where the depth bent, for it)
    f32 still[4];  // x: the history weight of a still pixel; y: 1 when still pixels keep more than moving ones
    f32 input_size[4];  // shading width/height and their reciprocals; sizes is the history extent
    f32 output_size[4]; // TAAU only: display width/height and reciprocals, for motion thresholds in display pixels
};
static_assert(offsetof(TaaUniforms, output_size) == 96 && sizeof(TaaUniforms) == 112);

} // namespace

void GpuRenderer3D::choose_temporal(FrameCtx& ctx) {
    const Scene3D& scene = ctx.scene;
    const GpuView3D* view = ctx.view;
    // Motion blur without temporal anti-aliasing takes its velocity from the same passes, with no jitter and no
    // history (the resolve passes this frame through): one sample, as under TAA.
    ctx.taa_settings = scene.taa;
    if (_capabilities.motion_blur && blur_without_taa(scene, view->_options.render_scale))
        ctx.taa_settings = {.enabled = true,
                            .blend = 0.0f,
                            .still_blend = 0.0f,
                            .sharpness = 0.0f,
                            .jitter_scale = 0.0f,
                            .jitter_samples = 1};
    const TemporalAA3D& taa_settings = ctx.taa_settings;
    ctx.taa = taa_settings.enabled;
    ctx.temporal = ctx.taa && taa_settings.blend > 0.0f;
    if (ctx.taa && !_capabilities.temporal_aa) {
        warn_once(_taa_warned, "3D: temporal anti-aliasing asked for, but this device cannot do it: off");
        ctx.taa = ctx.temporal = false;
    }
}

void GpuRenderer3D::setup_temporal(FrameCtx& ctx, bool needs_prepass) {
    GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    RenderDebugStats3D& stats = ctx.stats;
    const TemporalAA3D& taa_settings = ctx.taa_settings;
    // Temporal anti-aliasing (Scene3D::taa): every pass that draws the picture
    // uses a projection moved by this frame's sub-pixel jitter (`drawn`), while
    // what decides what is seen (the frustums, the cascades' fit) and what is
    // asked of the picture (the pick pass, Camera3D::project and ray) stay
    // exact. It replaces MSAA, and the sums that need the main pass's own
    // depth (the occlusion's, the contact shadows') are given the jittered
    // projection, so that they unproject what the pre-pass drew.
    if (ctx.taa && !(ensure_taa_targets(*view, taa_settings.sharpness > 0.0f) &&
                     (needs_prepass ? ensure_ao_targets(*view, scene.ambient_occlusion.half_resolution, ctx.ao_wanted,
                                                        ctx.contact_wanted, /*velocity=*/true)
                                    : ensure_velocity_target(*view)))) {
        ctx.taa = false;
    }
    if (!ctx.taa) {
        suspend_taa(*view);
    }
    // Depth of field reads the main pass's depth under temporal anti-aliasing, else the pre-pass's.
    const DepthOfField3D& dof = scene.camera_effects.depth_of_field;
    ctx.dof_wanted = dof.enabled && _capabilities.depth_of_field &&
                     scene.camera.projection == Projection3D::Perspective && (ctx.taa || view->_hdr) &&
                     (ctx.taa ? _taa_depth_sampled : _prepass_available);
    ctx.dof_prepass = ctx.dof_wanted && !ctx.taa;
    ctx.drawn = ctx.view_projections;
    if (ctx.taa) {
        const f32 phases = view->upscaled() ? 1.0f / (view->_options.render_scale * view->_options.render_scale) : 1.f;
        const u32 asked_phases = std::clamp(taa_settings.jitter_samples, 1u, max_taa_jitter_samples);
        const u32 period = std::clamp(static_cast<u32>(std::ceil(asked_phases * phases)), 1u, max_taa_jitter_samples);
        const Vec2f raw = taa_jitter(scene.debug.freeze_jitter ? 0u : view->_taa_frame++, period);
        ctx.jitter = {raw.x * taa_settings.jitter_scale, raw.y * taa_settings.jitter_scale};
        for (u32 s = 0; s < 2; ++s) {
            if (ctx.scenes[s]) {
                ctx.drawn[s] = jitter_projection(ctx.view_projections[s], ctx.jitter, view->extent());
            }
        }
        ctx.main_projection = jitter_projection(scene.camera.projection_matrix(ctx.aspect), ctx.jitter, view->extent());
        // The history is of no use after a resize, a cut, or a change of the kind of camera
        // (its pixels no longer line up).
        const bool ortho = scene.camera.projection == Projection3D::Orthographic;
        ctx.taa_reset = !view->_taa_valid || view->_taa_reset_asked || ortho != view->_taa_ortho;
        ctx.taa_reset = ctx.taa_reset || view->_taa_material_inputs != ctx.input_signature;
        view->_taa_material_inputs = ctx.input_signature;
        view->_taa_ortho = ortho;
        view->_taa_reset_asked = false;
    }
    stats.taa_reset = ctx.taa_reset;
    stats.taa_jitter = ctx.jitter;
    stats.samples = ctx.taa ? 1u : view->_samples;
}

bool GpuRenderer3D::ensure_velocity_target(GpuView3D& view) {
    const u32 w = static_cast<u32>(view._size.x), h = static_cast<u32>(view._size.y);
    if (view._ao_normals && view._ao_normals.width() == w && view._ao_normals.height() == h &&
        view._ao_normals.format() == hdr_format) {
        return true;
    }
    try {
        view._ao_normals =
            _device->create_target(w, h, hdr_format, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: velocity target not made", (LogFields{{.name = "reason", .value = e.what()}}));
        view._ao_normals = {};
        return false;
    }
    // Made now rather than on the first draw, as the view's own.
    for (const bool cull : {true, false}) {
        for (const Pass pass : {Pass::Opaque, Pass::Alpha, Pass::Additive}) {
            pipeline(hdr_format, 1, cull, pass, false, nullptr, /*velocity=*/true);
        }
    }
    return true;
}

// The linear depth chain of the pre-pass's depth (ao_depth_chain.comp): made with the first use and when the view's
// size changes. False when it cannot be made or built: the caller then reads the depth itself.

void GpuRenderer3D::suspend_taa(GpuView3D& view) {
    if (view._taa_valid || view._taa_frame != 0 || !view._taa_last.groups.empty() || !view._taa_now.groups.empty() ||
        !view._taa_last.ids.empty() || !view._taa_now.ids.empty()) {
        view._taa_valid = false;
        view._taa_coverage_key = 0;
        view._taa_reactive = false;
        view._taa_frame = 0;
        view._taa_last = {};
        view._taa_now = {};
    }
}

void GpuRenderer3D::release_taa(GpuView3D& view) {
    // Nothing made, nothing to forget: the common case of a view that never used it.
    if (!view._taa_depth && !view._taa_history[0] && !view._taa_valid) {
        return;
    }
    std::vector<GpuView3D::ParticleHistory>().swap(view._taa_particles);
    view._taa_gpu_particles.clear();
    view._taa_depth = {};
    view._taa_in = {};
    view._taa_sharp = {};
    view._taa_motion = {};
    view._taa_history = {};
    view._taa_confidence = {};
    view._taa_dilated = {};
    view._taa_valid = false;
    view._taa_coverage_key = 0;
    view._taa_reactive = false;
    view._taa_frame = 0;
    view._taa_last = {};
    view._taa_now = {};
}

bool GpuRenderer3D::ensure_taa_targets(GpuView3D& view, bool sharpen) {
    const u32 w = static_cast<u32>(view._size.x), h = static_cast<u32>(view._size.y);
    const auto sized = [&](const GpuTexture& t) { return t && t.width() == w && t.height() == h; };
    const u32 ow = static_cast<u32>(view.size().x), oh = static_cast<u32>(view.size().y);
    const auto output_sized = [&](const GpuTexture& t) { return t && t.width() == ow && t.height() == oh; };
    const f32 history_scale = view._options.temporal_history_scale;
    const u32 hw = static_cast<u32>(std::ceil(ow * history_scale)),
              hh = static_cast<u32>(std::ceil(oh * history_scale));
    const auto history_sized = [&](const GpuTexture& t) { return t && t.width() == hw && t.height() == hh; };
    bool made = false;
    try {
        constexpr SDL_GPUTextureUsageFlags stored =
            SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
        if (!sized(view._taa_depth)) {
            view._taa_depth = _device->create_target(w, h, _depth_format,
                                                     SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET |
                                                         (_taa_depth_sampled ? SDL_GPU_TEXTUREUSAGE_SAMPLER : 0));
            made = true;
        }
        for (GpuTexture& history : view._taa_history) {
            if (!history_sized(history)) {
                history = _device->create_target(hw, hh, hdr_format, stored);
                view._taa_valid = false; // nothing in it
                made = true;
            }
        }
        if (view.upscaled()) {
            for (GpuTexture& confidence : view._taa_confidence) {
                if (!history_sized(confidence)) {
                    confidence = _device->create_target(hw, hh, SDL_GPU_TEXTUREFORMAT_R16_FLOAT, stored);
                    view._taa_valid = false;
                    made = true;
                }
            }
        }
        for (GpuTexture& dilated : view._taa_dilated) {
            if (!history_sized(dilated)) {
                dilated = _device->create_target(hw, hh, SDL_GPU_TEXTUREFORMAT_R32_UINT, stored);
                view._taa_valid = false;
                made = true;
            }
        }
        if (!sized(view._taa_motion)) {
            view._taa_motion = _device->create_target(w, h, hdr_format,
                                                      SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
            view._taa_valid = false;
            made = true;
        }
        if (!view._hdr && !sized(view._taa_in)) {
            view._taa_in = _device->create_target(w, h, hdr_format,
                                                  SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
            made = true;
        }
        if ((sharpen || history_scale > 1.f) && !output_sized(view._taa_sharp)) {
            view._taa_sharp = _device->create_target(ow, oh, hdr_format, stored);
            made = true;
        } else if (!sharpen && history_scale == 1.f) {
            view._taa_sharp = {};
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: temporal anti-aliasing targets not made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        release_taa(view);
        return false;
    }
    if (made) {
        // Made now rather than on the first draw, as the view's own.
        for (const Pass pass : {Pass::Opaque, Pass::Alpha, Pass::Additive}) {
            pipeline(hdr_format, 1, true, pass);
            pipeline(hdr_format, 1, false, pass);
        }
        fullscreen(_post._output_shader.handle(), view._output_format);
    }
    return true;
}

namespace {

// Matching a copy with no id to last frame's: a copy in the same place in its mesh's list is
// taken to be the same if it has moved no more than match_by_place_move times its size, else
// the nearest of the mesh's copies within match_by_place_reach times its size is looked for.
constexpr f32 match_by_place_move = 8.0f;
constexpr f32 match_by_place_reach = 2.0f;

} // namespace

u64 GpuRenderer3D::copy_group_key(const DrawRef& ref) const {
    // By the mesh's serial, not its address: a mesh freed and another made in the same place would else inherit its
    // copies' past.
    u64 key = mix64(ref.mesh->serial * 2 + ref.scene);
    // Direct tables hold only opaque and masked draws. Avoid fetching a material for each of those.
    if (!ref.direct && pass_of(ref.draw->material) != Pass::Opaque)
        (void)taa_material_hash(key, ref.draw->material, ref.draw->material.texture.backend().get());
    return key;
}

void GpuRenderer3D::group_copies(GpuView3D& view, bool history_usable, bool same_groups) {
    GpuCopyHistory& now = view._taa_now;
    const GpuCopyHistory& last = view._taa_last;
    if (!same_groups)
        ++_taa_grouping;
    _taa_groups_refs = _refs_serial;
    _taa_settled = now.grouping = 0; // until match_copies has filled them
    now.groups.clear();
    std::vector<CopyGroup>& groups = _taa_groups;
    groups.clear();
    _taa_blended.clear();
    const u32 ref_count = static_cast<u32>(_refs.size());
    // Groups in order of first appearance, found by a table of them (open addressing, at most half full).
    std::vector<u32>& group_of = _taa_group_of;
    group_of.resize(ref_count);
    _taa_copy_refs.resize(ref_count);
    _taa_group_table.assign(std::bit_ceil(static_cast<std::size_t>(ref_count) * 2 + 1), ~0u);
    u64 key = 0;
    u32 id = 0;
    for (u32 r = 0; r < ref_count; ++r) {
        if (const u64 next = copy_group_key(_refs[r]); r == 0 || next != key) {
            key = next;
            const std::size_t mask = _taa_group_table.size() - 1;
            std::size_t at = mix64(key) & mask;
            while (_taa_group_table[at] != ~0u && groups[_taa_group_table[at]].key != key) {
                at = (at + 1) & mask;
            }
            if (_taa_group_table[at] == ~0u) {
                _taa_group_table[at] = static_cast<u32>(groups.size());
                groups.emplace_back(CopyGroup{key, 0, 0, 0, 0});
                groups.back().transparent = pass_of(_refs[r].draw->material) != Pass::Opaque;
            }
            id = _taa_group_table[at];
        }
        group_of[r] = id;
        if (groups[id].transparent)
            _taa_blended.push_back(r);
        _taa_copy_refs[r].slot = groups[id].count; // relative to the group until its first slot is known
        groups[id].count += _refs[r].copies;
    }
    u32 total = 0, effect_count = 0;
    for (CopyGroup& g : groups) {
        g.first = total;
        total += g.count;
        if (g.transparent) {
            g.effect_first = effect_count;
            effect_count += g.count;
        }
        now.groups.push_back({g.key, g.first, g.count, g.effect_first});
        const auto past = std::lower_bound(last.groups.begin(), last.groups.end(), g.key,
                                           [](const GpuCopyHistory::Span& s, u64 key) { return s.key < key; });
        if (history_usable && past != last.groups.end() && past->key == g.key) {
            g.past_first = past->first;
            g.past_count = past->count;
            g.past_effect_first = past->effect_first;
        } else {
            g.past_first = g.past_count = ~0u;
        }
    }
    std::sort(now.groups.begin(), now.groups.end(),
              [](const GpuCopyHistory::Span& a, const GpuCopyHistory::Span& b) { return a.key < b.key; });
    now.matrices.resize(total);
    now.effects.assign(effect_count, 0);
    _taa_matched.assign(effect_count, ~0u);
    _taa_prev.resize(total);
    _taa_slow.resize(total);
    // Each draw's first slot among its group's, and where the same place was last frame.
    for (u32 r = 0; r < ref_count; ++r) {
        const CopyGroup& g = groups[group_of[r]];
        const bool same_count = g.past_count == g.count;
        const auto offset = _taa_copy_refs[r].slot;
        _taa_copy_refs[r] = {g.first + offset, same_count ? g.past_first + offset : ~0u,
                             g.transparent ? g.effect_first + offset : ~0u,
                             same_count && g.past_effect_first != ~0u ? g.past_effect_first + offset : ~0u};
    }
}

void GpuRenderer3D::find_awake_copies(const FrameCtx& ctx) {
    // Not a scene's own opaque draw of rigid copies with no id: those stay as they are for as long as the refs do.
    constexpr u32 chunk = 512, parallel_from = 2048; // copies a task, and from how many (as cull_and_upload's)
    _taa_awake.clear();
    _taa_awake_tasks.assign(1, 0);
    _taa_awake_grouping = _taa_grouping;
    u32 in_task = 0, copies = 0;
    for (const Piece& piece : _pieces) {
        const DrawRef& ref = _refs[piece.ref];
        if (!ref.batch && !ref.skinned && !_taa_groups[_taa_group_of[piece.ref]].transparent &&
            !ctx.scenes[ref.scene]->instances_exposed() &&
            std::none_of(ref.instances + piece.begin, ref.instances + piece.end,
                         [](const MeshInstance3D& copy) { return copy.id != 0 || copy.history_id != 0; }))
            continue;
        _taa_awake.push_back(piece);
        copies += piece.end - piece.begin;
        if ((in_task += piece.end - piece.begin) >= chunk) {
            _taa_awake_tasks.push_back(static_cast<u32>(_taa_awake.size()));
            in_task = 0;
        }
    }
    if (copies < parallel_from)
        _taa_awake_tasks.assign(1, 0);
    if (_taa_awake_tasks.back() != _taa_awake.size())
        _taa_awake_tasks.push_back(static_cast<u32>(_taa_awake.size()));
}

void GpuRenderer3D::match_copies(const FrameCtx& ctx, JobSystem* jobs, bool skinned) {
    // A copy's past is looked for in the last frame's copies of the same mesh in the
    // same scene (the world or the overlay): by its explicit history_id, else its legacy id
    // (a copy of that mesh with that id), else by its place in the mesh's copies in
    // draw order, when there are as many as before and it has not moved more than
    // eight times its size (else it is probably another one). Failing that, by where it
    // is: the nearest copy of the mesh last frame within twice its size (a crowd that
    // lost one in the middle of its list, or gained one, still matches). A copy none of
    // these find has no past: new. The camera's own motion is not part of any of this.
    //
    // Most copies need none of that: no id, and the same matrix in the same place as
    // last frame (or no history to look in). Those are settled first, in pieces on the
    // workers when there are many; the rest are marked and taken here in draw order, so
    // that "the first copy with an id wins" holds however the pieces were run.
    GpuView3D& view = *ctx.view;
    const bool history_usable = !ctx.taa_reset;
    GpuCopyHistory& now = view._taa_now;
    const GpuCopyHistory& last = view._taa_last;
    now.ids.clear();
    // The same refs make the same groups, but for the blended ones, whose material may have changed alone.
    const bool same_groups = _taa_groups_refs == _refs_serial && std::ranges::all_of(_taa_blended, [&](u32 r) {
                                 return copy_group_key(_refs[r]) == _taa_groups[_taa_group_of[r]].key;
                             });
    // Then a copy that stays as it was submitted is in both of the view's records already, and its answer (it has not
    // moved) in the scratch: only the others, the awake ones, are taken again.
    const bool held = same_groups && history_usable && last.grouping == _taa_grouping &&
                      now.grouping == _taa_grouping && _taa_settled == _taa_grouping;
    if (held) {
        if (_taa_awake_grouping != _taa_grouping)
            find_awake_copies(ctx);
        std::ranges::fill(now.effects, 0);
        std::ranges::fill(_taa_matched, ~0u);
        for (CopyGroup& g : _taa_groups)
            if (std::exchange(g.grid_made, false))
                g.grid.clear(); // (of the record before)
    } else {
        group_copies(view, history_usable, same_groups);
        // Skinned copies: each copy's joints in the frame's (a place in `now.joints`), and where its past is, for the
        // joints of last frame to be found by the same match as its model matrix.
        const std::size_t total = now.matrices.size();
        now.joint_first.resize(skinned ? total : 0);
        if (skinned) {
            _taa_past.resize(total);
            _taa_prev_joint.resize(total);
        }
    }
    const std::vector<Piece>& pieces = held ? _taa_awake : _pieces;
    const std::vector<u32>& tasks = held ? _taa_awake_tasks : _tasks;
    const auto settle = [&](const Piece& piece) {
        const DrawRef& ref = _refs[piece.ref];
        const CopyRef& place = _taa_copy_refs[piece.ref];
        for (u32 i = piece.begin; i < piece.end; ++i) {
            const MeshInstance3D& instance = ref.instances[i];
            const u32 flat = piece.flat + (i - piece.begin);
            now.matrices[place.slot + i] = instance.transform;
            if (skinned) {
                now.joint_first[place.slot + i] = ref.skinned ? ref.joint_base + ref.skin_first[i] : ~0u;
            }
            Mat4f before = instance.transform;
            bool settled = instance.history_id == 0 && instance.id == 0;
            if (settled && history_usable) {
                // Most copies have not moved at all: no need to measure how far.
                settled = place.past != ~0u && (before = last.matrices[place.past + i],
                                                std::memcmp(before.m, instance.transform.m, sizeof(before.m)) == 0);
            }
            _taa_slow[flat] = settled ? 0 : 1;
            if (settled) {
                before.m[3] = 0.0f;
                _taa_prev[flat] = before;
                if (history_usable && place.effect != ~0u && place.past_effect != ~0u)
                    _taa_matched[place.effect + i] = place.past_effect + i;
                if (skinned) {
                    // Not moved at all (or no history to look in: nothing to compare with, posed as now).
                    _taa_past[flat] = history_usable && place.past != ~0u ? place.past + i : ~0u;
                }
            }
        }
    };
    if (jobs && tasks.size() > 2) {
        jobs->parallel_for(static_cast<i32>(tasks.size() - 1), [&](i32 t) {
            for (u32 p = tasks[static_cast<u32>(t)]; p < tasks[static_cast<u32>(t) + 1]; ++p) {
                settle(pieces[p]);
            }
        });
    } else {
        for (const Piece& piece : pieces) {
            settle(piece);
        }
    }
    now.grouping = _taa_grouping;
    _taa_settled = history_usable && last.grouping == _taa_grouping ? _taa_grouping : 0;
    // The common still, unskinned case needs neither the per-draw fallback nor joint offsets.
    if (!held && !skinned && std::ranges::find(_taa_slow, 1) == _taa_slow.end())
        return;
    for (const Piece& piece : pieces) { // in the draws' order
        const u32 r = piece.ref;
        const DrawRef& ref = _refs[r];
        CopyGroup& g = _taa_groups[_taa_group_of[r]];
        const bool known = g.past_first != ~0u;
        const bool same_count = known && g.past_count == g.count;
        for (u32 i = piece.begin, flat = piece.flat; i < piece.end; ++i, ++flat) {
            if (!_taa_slow[flat]) {
                continue;
            }
            const MeshInstance3D& instance = ref.instances[i];
            const u32 slot = _taa_copy_refs[r].slot + i;
            Mat4f before = instance.transform;
            bool fresh = false;
            u32 past_slot = ~0u; // where the copy was last frame (its record's place)
            {
                bool by_id = false;
                if (instance.history_id != 0 || instance.id != 0) {
                    const u64 identity = instance.history_id ? instance.history_id : instance.id;
                    const u64 domain = instance.history_id ? 0xd6e8feb86659fd93ULL : 0;
                    const u64 id_key = mix64(g.key ^ (identity * 0x9e3779b97f4a7c15ULL) ^ domain);
                    // Recorded whether or not there is a past to look in: the next frame's would else find none.
                    if (now.ids.emplace(id_key, slot).second &&
                        history_usable) { // a second copy with the id is matched by place
                        const auto it = last.ids.find(id_key);
                        if (it != last.ids.end()) {
                            before = last.matrices[it->second];
                            past_slot = it->second;
                        } else {
                            fresh = true;
                        }
                        by_id = true;
                    }
                }
                if (!by_id && history_usable) {
                    bool matched = false;
                    if (same_count) {
                        before = last.matrices[g.past_first + (slot - g.first)];
                        matched = std::memcmp(before.m, instance.transform.m, sizeof(before.m)) == 0;
                    }
                    if (matched) {
                        past_slot = g.past_first + (slot - g.first);
                    }
                    if (!matched && known) {
                        Vec3f c;
                        f32 radius = 0.0f;
                        sphere_of(instance.transform, ref.center, ref.radius, c, radius);
                        // Stable collection order is the common moving-copy path. A
                        // tighter transparent radius still permits distant reorders
                        // to fall back to spatial matching.
                        const auto reach = g.transparent ? match_by_place_reach : match_by_place_move;
                        matched = same_count && length_squared(c - before.apply(ref.center)) <=
                                                    reach * reach * radius * radius + 1e-6f;
                        if (matched) {
                            past_slot = g.past_first + (slot - g.first);
                        }
                    }
                    if (!matched && known) {
                        Vec3f c;
                        f32 radius = 0.0f;
                        sphere_of(instance.transform, ref.center, ref.radius, c, radius);
                        // By place in the world: the nearest of last frame's copies of this mesh within twice its size.
                        const f32 reach = std::max(match_by_place_reach * radius, 1e-3f);
                        const auto cell_of = [&](f32 v) { return static_cast<i32>(std::floor(v / g.cell)); };
                        const auto key_of = [](i32 x, i32 y, i32 z) {
                            return mix64((static_cast<u64>(static_cast<u32>(x)) << 42) ^
                                         (static_cast<u64>(static_cast<u32>(y)) << 21) ^
                                         static_cast<u64>(static_cast<u32>(z)));
                        };
                        if (!g.grid_made) {
                            g.grid_made = true;
                            g.cell = reach;
                            for (u32 k = 0; k < g.past_count; ++k) {
                                const Vec3f p = last.matrices[g.past_first + k].apply(ref.center);
                                g.grid.emplace(key_of(cell_of(p.x), cell_of(p.y), cell_of(p.z)), k);
                            }
                        }
                        f32 best = reach * reach;
                        u32 found = ~0u;
                        const i32 cx = cell_of(c.x), cy = cell_of(c.y), cz = cell_of(c.z);
                        const i32 span = std::max(1, static_cast<i32>(std::ceil(reach / g.cell)));
                        for (i32 dz = -span; dz <= span; ++dz) {
                            for (i32 dy = -span; dy <= span; ++dy) {
                                for (i32 dx = -span; dx <= span; ++dx) {
                                    const auto [from, to] = g.grid.equal_range(key_of(cx + dx, cy + dy, cz + dz));
                                    for (auto it = from; it != to; ++it) {
                                        const f32 d = length_squared(
                                            last.matrices[g.past_first + it->second].apply(ref.center) - c);
                                        if (d < best) {
                                            best = d;
                                            found = it->second;
                                        }
                                    }
                                }
                            }
                        }
                        matched = found != ~0u;
                        if (matched) {
                            before = last.matrices[g.past_first + found];
                            past_slot = g.past_first + found;
                        }
                    }
                    // Keep the wider ordinal motion fallback for a fast copy
                    // whose old location lies outside the spatial search. It
                    // runs last so separated reorders still match by place.
                    if (!matched && same_count && g.transparent) {
                        before = last.matrices[g.past_first + (slot - g.first)];
                        Vec3f centre;
                        f32 radius;
                        sphere_of(instance.transform, ref.center, ref.radius, centre, radius);
                        matched = length_squared(centre - before.apply(ref.center)) <=
                                  match_by_place_move * match_by_place_move * radius * radius + 1e-6f;
                        if (matched)
                            past_slot = g.past_first + (slot - g.first);
                    }
                    fresh = !matched;
                }
            }
            if (fresh) {
                before = instance.transform;
                past_slot = ~0u;
            }
            before.m[3] = fresh ? 1.0f : 0.0f; // a zero in any placing: free to say "no past"
            _taa_prev[flat] = before;
            const auto effect = _taa_copy_refs[r].effect;
            if (effect != ~0u)
                _taa_matched[effect + i] = past_slot != ~0u && g.past_effect_first != ~0u
                                               ? g.past_effect_first + (past_slot - g.past_first)
                                               : ~0u;
            if (skinned) {
                _taa_past[flat] = past_slot;
            }
        }
    }
    if (skinned) {
        // The joints of the copy's past: where that copy's range started in last frame's, if it was a skinned copy
        // then.
        for (const Piece& piece : pieces)
            for (u32 f = piece.flat; f < piece.flat + (piece.end - piece.begin); ++f) {
                const u32 past = _taa_past[f];
                _taa_prev_joint[f] = past != ~0u && past < last.joint_first.size() ? last.joint_first[past] : ~0u;
            }
    }
}

const GpuTexture* GpuRenderer3D::resolve_taa(SDL_GPUCommandBuffer* commands, GpuView3D& view, const GpuTexture& input,
                                             const TemporalAA3D& taa, bool reset, Vec2f jitter, bool reactive,
                                             bool reject, bool fixed_jitter, const GpuTexture* depth, bool overlaid,
                                             RenderDebugStats3D& stats) {
    const f32 w = static_cast<f32>(view.size().x), h = static_cast<f32>(view.size().y);
    const GpuTexture& past_motion = reset ? view._ao_normals : view._taa_motion;
    const f32 sharpness = std::clamp(taa.sharpness, 0.0f, 1.0f);
    const bool sharpened = sharpness > 0.0f && view._taa_sharp;
    // A still pixel's history weight: the mean of the frames the history holds while they are few (it reads them
    // exactly; kept at still_blend, a cut's first frames would weigh for long), then still_blend. At blend or below
    // (or with a blend of 0, no history anywhere), still pixels are treated as moving ones.
    const f32 blend = std::clamp(taa.blend, 0.0f, 0.98f);
    const f32 most = std::clamp(taa.still_blend, 0.0f, 0.98f);
    const bool hold = blend > 0.0f && most > blend;
    const u32 held = reset ? 0u : view._taa_held;
    const f32 still_blend = std::min(most, 1.0f - 1.0f / static_cast<f32>(held + 1));
    const auto dispatch = [&](const GpuTexture& target, const GpuTexture& current, const GpuTexture& history,
                              f32 sharpen, f32 amount) {
        const bool upscale = view.upscaled() && sharpen == 0.0f;
        const f32 rw = upscale ? static_cast<f32>(target.width()) : w,
                  rh = upscale ? static_cast<f32>(target.height()) : h;
        const std::array<SDL_GPUTextureSamplerBinding, 7> inputs{
            SDL_GPUTextureSamplerBinding{current.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{history.handle(), _owner->_sampler_linear},
            SDL_GPUTextureSamplerBinding{view._ao_normals.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{past_motion.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{depth ? depth->handle() : _owner->_white.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{view._taa_dilated[view._taa_read].handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{upscale && !reset ? view._taa_confidence[view._taa_read].handle()
                                                           : _owner->_white.handle(),
                                         _owner->_sampler_linear}};
        const TaaUniforms u{
            {rw, rh, 1.0f / rw, 1.0f / rh},
            {blend, reset ? 1.0f : 0.0f, sharpen, amount},
            {jitter.x, jitter.y, (reactive || view._taa_reactive) ? (fixed_jitter ? 2.0f : 1.0f) : 0.0f,
             reject ? 1.0f : 0.0f},
            {depth ? 1.0f : 0.0f, overlaid ? overlay_split : 2.0f, depth && sharpened ? 1.0f : 0.0f, 0.0f},
            {still_blend, hold ? 1.0f : 0.0f, std::max(blend, most), 0.0f},
            {static_cast<f32>(current.width()), static_cast<f32>(current.height()), 1.0f / current.width(),
             1.0f / current.height()},
            {w, h, 1.0f / w, 1.0f / h}};
        // (The sharpening dispatch binds this frame's velocities as its second output too, and writes nothing there;
        // it reads them, with where the depth bent, as its last input.)
        auto* pipeline = upscale ? _taau_pipeline : _taa_pipeline;
        if (!compute_pass_two(commands, pipeline, target, view._taa_dilated[1 - view._taa_read],
                              std::span{inputs}.first(upscale ? 7 : 6), &u,
                              upscale ? sizeof(u) : offsetof(TaaUniforms, output_size), {},
                              upscale ? &view._taa_confidence[1 - view._taa_read] : nullptr)) {
            return false;
        }
        ++stats.taa_dispatches;
        return true;
    };
    const u32 write = 1 - view._taa_read;
    // A history never written is not read (the shader stops at "no history"), but something valid is bound.
    if (!dispatch(view._taa_history[write], input, reset ? input : view._taa_history[view._taa_read], 0.0f, 0.0f)) {
        return &input;
    }
    view._taa_read = write;
    view._taa_reactive = reactive;
    view._taa_held = reset ? 1u : std::min(view._taa_held + 1u, 1000u);
    const GpuTexture* shown = &view._taa_history[write];
    if (view._options.temporal_history_scale > 1.f) {
        // Downsample in linear light before bloom, exposure and output. Sharpening shares this pass.
        const std::array<SDL_GPUTextureSamplerBinding, 2> inputs{
            SDL_GPUTextureSamplerBinding{shown->handle(), _owner->_sampler_linear},
            SDL_GPUTextureSamplerBinding{view._taa_dilated[write].handle(), _point_sampler}};
        const f32 params[8] = {w, h, 1.f / w, 1.f / h, sharpness, depth ? 1.f : 0.f, 0.f, 0.f};
        if (compute_pass(commands, _taau_output_pipeline, view._taa_sharp, inputs, params, sizeof(params))) {
            ++stats.taa_dispatches;
            shown = &view._taa_sharp;
        }
        return shown;
    }
    if (sharpened && dispatch(view._taa_sharp, *shown, *shown, 1.0f, sharpness)) {
        shown = &view._taa_sharp;
    }
    return shown;
}

bool GpuRenderer3D::ensure_blur_targets(GpuView3D& view, u32 tile) {
    const u32 w = static_cast<u32>(view.size().x), h = static_cast<u32>(view.size().y);
    const u32 tw = (w + tile - 1) / tile, th = (h + tile - 1) / tile;
    const auto sized = [](const GpuTexture& t, u32 x, u32 y) { return t && t.width() == x && t.height() == y; };
    constexpr SDL_GPUTextureUsageFlags stored =
        SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
    try {
        if (!sized(view._blur_prepared, w, h))
            view._blur_prepared = _device->create_target(w, h, hdr_format, stored);
        if (!sized(view._blur_result, w, h))
            view._blur_result = _device->create_target(w, h, hdr_format, stored);
        for (GpuTexture& tiles : view._blur_tiles)
            if (!sized(tiles, tw, th))
                tiles = _device->create_target(tw, th, hdr_format, stored);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: motion blur targets not made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        view._blur_prepared = {};
        view._blur_result = {};
        view._blur_tiles = {};
        return false;
    }
    return true;
}

const GpuTexture* GpuRenderer3D::motion_blur(FrameCtx& ctx, const GpuTexture& source) {
    const MotionBlur3D& blur = ctx.scene.camera_effects.motion_blur;
    if (!blur.enabled)
        return &source;
    GpuView3D& view = *ctx.view;
    if (!_capabilities.motion_blur) {
        warn_once(_motion_blur_warned, "3D: motion blur asked for, but this device cannot do it: off");
        return &source;
    }
    if (!ctx.taa) {
        warn_once(_motion_blur_taa_warned,
                  "3D: motion blur needs temporal anti-aliasing's passes (for its velocity), which did not run: off");
        return &source;
    }
    // The step since the last blurred render, in Scene3D::time (MotionBlur3D::target_fps); 0 when unknown.
    const f32 time = ctx.scene.time;
    const f32 step = view._blur_time_seen && time > view._blur_time && time - view._blur_time <= 1.0f
                         ? time - view._blur_time
                         : 0.0f;
    view._blur_time = time;
    view._blur_time_seen = true;
    const BlurShape shape = blur_shape(blur, static_cast<f32>(view.size().y), step);
    ctx.blurred = true; // its targets stay while it is asked for, even on a frame it skips
    if (!ctx.blur_velocity || shape.scale <= 0.0f || shape.longest < 0.5f)
        return &source;
    if (!ensure_blur_targets(view, shape.tile))
        return &source;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    const f32 w = static_cast<f32>(view.size().x), h = static_cast<f32>(view.size().y);
    // 1. Each pixel's smear and distance.
    {
        const bool depth = _taa_depth_sampled && view._taa_depth;
        const bool separate = depth && blur.camera_scale < 1.0f;
        struct {
            f32 inverse_now[16], before[16];
            f32 size[4], shape[4], depth[4], unproject_zw[4];
        } u{};
        const Mat4f inverse_now = ctx.view_projections[0].inverse();
        std::memcpy(u.inverse_now, inverse_now.m, sizeof(u.inverse_now));
        std::memcpy(u.before, ctx.blur_before.m, sizeof(u.before));
        const f32 size[4] = {w, h, 1.0f / w, 1.0f / h};
        std::memcpy(u.size, size, sizeof(size));
        u.shape[0] = shape.scale;
        u.shape[1] = shape.longest;
        u.shape[2] = std::clamp(blur.camera_scale, 0.0f, 1.0f);
        u.shape[3] = separate ? 1.0f : 0.0f;
        u.depth[0] = depth ? 1.0f : 0.0f;
        u.depth[1] = ctx.overlaid ? overlay_split : 2.0f;
        const Unprojection unproject = unproject_coefficients(ctx.main_projection);
        std::memcpy(u.unproject_zw, unproject.zw, sizeof(u.unproject_zw));
        const std::array<SDL_GPUTextureSamplerBinding, 2> inputs{
            SDL_GPUTextureSamplerBinding{view._taa_dilated[view._taa_read].handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{depth ? view._taa_depth.handle() : _owner->_white.handle(), _point_sampler}};
        if (!compute_pass(commands, _blur_prepare_pipeline, view._blur_prepared, inputs, &u, sizeof(u)))
            return &source;
    }
    // 2. The longest smear a tile: a work group a tile.
    {
        const f32 params[4] = {static_cast<f32>(shape.tile), w, h, 0.0f};
        const SDL_GPUStorageTextureReadWriteBinding output{.texture = view._blur_tiles[0].handle()};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &output, 1, nullptr, 0);
        if (!pass)
            return &source;
        const SDL_GPUTextureSamplerBinding input{view._blur_prepared.handle(), _point_sampler};
        SDL_BindGPUComputePipeline(pass, _blur_tiles_pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, &input, 1);
        SDL_PushGPUComputeUniformData(commands, 0, params, sizeof(params));
        SDL_DispatchGPUCompute(pass, view._blur_tiles[0].width(), view._blur_tiles[0].height(), 1);
        SDL_EndGPUComputePass(pass);
    }
    // 3. The longest round each tile.
    {
        const f32 params[4] = {static_cast<f32>(view._blur_tiles[0].width()),
                               static_cast<f32>(view._blur_tiles[0].height()), 0.0f, 0.0f};
        const SDL_GPUTextureSamplerBinding input{view._blur_tiles[0].handle(), _point_sampler};
        if (!compute_pass(commands, _blur_neighbours_pipeline, view._blur_tiles[1], std::span{&input, 1}, params,
                          sizeof(params)))
            return &source;
    }
    // 4. The gather.
    {
        const u32 samples = std::clamp(blur.samples, 4u, 32u) & ~1u; // even: the samples alternate two directions
        struct {
            f32 size[4], shape[4];
        } params{{w, h, 1.0f / w, 1.0f / h}, {static_cast<f32>(shape.tile), static_cast<f32>(samples), 0.0f, 0.0f}};
        const std::array<SDL_GPUTextureSamplerBinding, 3> inputs{
            SDL_GPUTextureSamplerBinding{source.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{view._blur_prepared.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{view._blur_tiles[1].handle(), _point_sampler}};
        if (!compute_pass(commands, _blur_gather_pipeline, view._blur_result, inputs, &params, sizeof(params)))
            return &source;
    }
    ctx.stats.motion_blur_dispatches += 4;
    return &view._blur_result;
}

bool GpuRenderer3D::ensure_dof_targets(GpuView3D& view, bool autofocus) {
    const u32 w = static_cast<u32>(view.size().x), h = static_cast<u32>(view.size().y);
    const u32 hw = (w + 1) / 2, hh = (h + 1) / 2;
    const u32 tw = (hw + 7) / 8, th = (hh + 7) / 8;
    const auto sized = [](const GpuTexture& t, u32 x, u32 y) { return t && t.width() == x && t.height() == y; };
    constexpr SDL_GPUTextureUsageFlags stored =
        SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
    try {
        for (GpuTexture* t : {&view._dof_half, &view._dof_half_blur, &view._dof_blurred, &view._dof_reach})
            if (!sized(*t, hw, hh))
                *t = _device->create_target(hw, hh, hdr_format, stored);
        if (!sized(view._dof_result, w, h))
            view._dof_result = _device->create_target(w, h, hdr_format, stored);
        for (GpuTexture& tiles : view._dof_tiles)
            if (!sized(tiles, tw, th))
                tiles = _device->create_target(tw, th, hdr_format, stored);
        if (autofocus)
            for (GpuTexture& focus : view._dof_focus)
                if (!focus) {
                    focus = _device->create_target(1, 1, hdr_format, stored);
                    view._dof_focus_valid = false;
                }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: depth of field targets not made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        for (GpuTexture* t :
             {&view._dof_half, &view._dof_half_blur, &view._dof_blurred, &view._dof_reach, &view._dof_result})
            *t = {};
        view._dof_tiles = {};
        view._dof_focus = {};
        return false;
    }
    return true;
}

const GpuTexture* GpuRenderer3D::depth_of_field(FrameCtx& ctx, const GpuTexture& source) {
    const DepthOfField3D& dof = ctx.scene.camera_effects.depth_of_field;
    if (!dof.enabled)
        return &source;
    if (!_capabilities.depth_of_field) {
        warn_once(_dof_warned, "3D: depth of field asked for, but this device cannot do it: off");
        return &source;
    }
    GpuView3D& view = *ctx.view;
    if (!ctx.dof_wanted)
        return &source; // an orthographic camera, or no depth this device can sample
    // Under temporal anti-aliasing the main pass's depth (the overlay in its slice), else the pre-pass's (no overlay).
    const GpuTexture* depth = ctx.taa ? &view._taa_depth : ctx.prepass_ran ? &view._ao_depth : nullptr;
    ctx.focused = true; // its targets stay while it is asked for
    if (!depth || !*depth || !ensure_dof_targets(view, dof.autofocus))
        return &source;
    // The easing's step: Scene3D::time's when it moves forward (at most a second), else the wall clock's (at most a
    // quarter of a second), as auto exposure's.
    const auto now = std::chrono::steady_clock::now();
    f32 step = 0.0f;
    if (view._dof_time_seen) {
        const f32 moved = ctx.scene.time - view._dof_time;
        step = moved > 0.0f && moved <= 1.0f
                   ? moved
                   : std::min(0.25f, std::chrono::duration<f32>(now - view._dof_wall).count());
    }
    view._dof_time = ctx.scene.time;
    view._dof_time_seen = true;
    view._dof_wall = now;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    const f32 w = static_cast<f32>(view.size().x), h = static_cast<f32>(view.size().y);
    const f32 widest = std::clamp(dof.max_blur, 0.0f, 0.05f) * h;
    struct {
        f32 size[4], lens[4], depth[4], unproject_zw[4], extra[4];
    } u{};
    const f32 size[4] = {w, h, 1.0f / w, 1.0f / h};
    std::memcpy(u.size, size, sizeof(size));
    u.lens[0] = depth_of_field_radius(dof, ctx.scene.camera, h, std::numeric_limits<f32>::infinity());
    u.lens[1] = std::max(dof.focus_distance, 1e-3f);
    u.lens[2] = widest;
    u.lens[3] = dof.autofocus ? 1.0f : 0.0f;
    u.depth[0] = 1.0f;
    u.depth[1] = ctx.taa && ctx.overlaid ? overlay_split : 2.0f;
    const Unprojection unproject = unproject_coefficients(ctx.main_projection);
    std::memcpy(u.unproject_zw, unproject.zw, sizeof(u.unproject_zw));
    const SDL_GPUTextureSamplerBinding depth_input{depth->handle(), _point_sampler};
    u32 dispatches = 0;
    // 0. Autofocus: this render's focus from the last render's, toward what is at the focus point.
    const GpuTexture* focus = &_owner->_white;
    if (dof.autofocus) {
        const u32 write = 1 - view._dof_focus_read;
        u.extra[0] = std::clamp(dof.focus_point.x, 0.0f, 1.0f);
        u.extra[1] = std::clamp(dof.focus_point.y, 0.0f, 1.0f);
        u.extra[2] = dof.focus_time > 0.0f ? 1.0f - std::exp(-step / dof.focus_time) : 1.0f;
        u.extra[3] = view._dof_focus_valid ? 0.0f : 1.0f;
        const std::array<SDL_GPUTextureSamplerBinding, 2> inputs{
            depth_input, SDL_GPUTextureSamplerBinding{view._dof_focus[view._dof_focus_read].handle(), _point_sampler}};
        if (!compute_pass(commands, _dof_focus_pipeline, view._dof_focus[write], inputs, &u, sizeof(u)))
            return &source;
        ++dispatches;
        view._dof_focus_read = write;
        view._dof_focus_valid = true;
        focus = &view._dof_focus[write];
        u.extra[0] = u.extra[1] = u.extra[2] = u.extra[3] = 0.0f;
    }
    const SDL_GPUTextureSamplerBinding focus_input{focus->handle(), _point_sampler};
    // 1. The half-size picture, each texel's radius and distance.
    {
        const std::array<SDL_GPUTextureSamplerBinding, 3> inputs{
            SDL_GPUTextureSamplerBinding{source.handle(), _point_sampler}, depth_input, focus_input};
        if (!compute_pass_two(commands, _dof_prepare_pipeline, view._dof_half, view._dof_half_blur, inputs, &u,
                              sizeof(u)))
            return &source;
        ++dispatches;
    }
    // 2. The widest blurs a tile (a work group a tile of 8 x 8 half texels), then the near ones spread as far as they
    // reach.
    {
        const SDL_GPUStorageTextureReadWriteBinding output{.texture = view._dof_tiles[0].handle()};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &output, 1, nullptr, 0);
        if (!pass)
            return &source;
        const SDL_GPUTextureSamplerBinding input{view._dof_half_blur.handle(), _point_sampler};
        SDL_BindGPUComputePipeline(pass, _dof_tiles_pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, &input, 1);
        SDL_DispatchGPUCompute(pass, view._dof_tiles[0].width(), view._dof_tiles[0].height(), 1);
        SDL_EndGPUComputePass(pass);
        const f32 reach[4] = {std::ceil(widest / 16.0f), 0.0f, 0.0f, 0.0f};
        const SDL_GPUTextureSamplerBinding tiles{view._dof_tiles[0].handle(), _point_sampler};
        if (!compute_pass(commands, _dof_spread_pipeline, view._dof_tiles[1], std::span{&tiles, 1}, reach,
                          sizeof(reach)))
            return &source;
        dispatches += 2;
    }
    // 3. The gather, at half size: the spiral's step by quality (half texels; about r^2 / (2 step) samples out to r).
    {
        static constexpr f32 steps[3] = {2.0f, 1.0f, 0.5f};
        const u32 blades = dof.blades >= 3 ? std::min(dof.blades, 12u) : 0u;
        const f32 shape[4] = {steps[std::min(dof.quality, 2u)], widest, static_cast<f32>(blades),
                              dof.blade_rotation * (3.14159265f / 180.0f)};
        const std::array<SDL_GPUTextureSamplerBinding, 3> inputs{
            SDL_GPUTextureSamplerBinding{view._dof_half.handle(), _owner->_sampler_linear},
            SDL_GPUTextureSamplerBinding{view._dof_half_blur.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{view._dof_tiles[1].handle(), _point_sampler}};
        if (!compute_pass_two(commands, _dof_gather_pipeline, view._dof_blurred, view._dof_reach, inputs, shape,
                              sizeof(shape)))
            return &source;
        ++dispatches;
    }
    // 4. Each full pixel between itself and the blur.
    {
        const std::array<SDL_GPUTextureSamplerBinding, 5> inputs{
            SDL_GPUTextureSamplerBinding{source.handle(), _point_sampler}, depth_input, focus_input,
            SDL_GPUTextureSamplerBinding{view._dof_blurred.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{view._dof_reach.handle(), _point_sampler}};
        if (!compute_pass(commands, _dof_combine_pipeline, view._dof_result, inputs, &u, sizeof(u)))
            return &source;
        ++dispatches;
    }
    ctx.stats.dof_dispatches += dispatches;
    return &view._dof_result;
}

void GpuRenderer3D::resolve_history(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    RenderDebugStats3D& stats = ctx.stats;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    const TemporalAA3D& taa_settings = ctx.taa_settings;
    // The resolve: this frame into the history, before bloom and the tonemap,
    // which see the finished picture. The next frame finds the cameras and the
    // copies as they are now.
    if (ctx.taa) {
        // Without this frame's velocity (the pre-pass would not begin) the resolve must not trust the texture, nor
        // the next frame the history: it is a reset, and the stale velocity stays where it is.
        if (!ctx.velocity_drawn) {
            warn_once(_taa_prepass_warned,
                      "3D: temporal anti-aliasing: the velocity pass could not begin, so this frame has no history");
        }
        // The main pass's depth (the overlay's in front, in its slice of the range): the resolve takes the velocity
        // of the nearest surface round each pixel at an edge.
        const bool depth = _taa_depth_sampled && view->_taa_depth;
        ctx.blur_before = view->_taa_prior[0];
        ctx.blur_velocity = ctx.velocity_drawn && !ctx.taa_reset && view->_taa_valid;
        ctx.shown = resolve_taa(commands, *view,
                                ctx.shown    ? *ctx.shown
                                : view->_hdr ? view->_scene
                                             : view->_taa_in,
                                taa_settings, ctx.taa_reset || !ctx.velocity_drawn, ctx.jitter, ctx.taa_reactive,
                                ctx.coverage_key != view->_taa_coverage_key, ctx.scene.debug.freeze_jitter,
                                depth ? &view->_taa_depth : nullptr, ctx.overlaid, stats);
        view->_taa_valid = ctx.velocity_drawn;
        for (u32 s = 0; s < 2; ++s) {
            if (ctx.scenes[s]) {
                view->_taa_prior[s] = ctx.view_projections[s];
            }
        }
        std::swap(view->_taa_last, view->_taa_now);
#ifndef KIN_OMIT_GPU_PARTICLES
        view->_taa_particles.swap(_particle_history_now);
        // Snapshot the raw ring slots after this view's consumers. Each view owns
        // its previous draw, even with several updates or other views in between.
        std::erase_if(view->_taa_gpu_particles, [&](const auto& h) {
            return std::none_of(_particle_batches.begin(), _particle_batches.end(),
                                [&](const auto& b) { return b.gpu_history == h; });
        });
        if (!view->_taa_gpu_particles.empty()) {
            auto* copy = SDL_BeginGPUCopyPass(commands);
            for (const auto& h : view->_taa_gpu_particles) {
                const auto batch = std::find_if(_particle_batches.begin(), _particle_batches.end(),
                                                [&](const auto& b) { return b.gpu_history == h; });
                h->valid = copy && ctx.velocity_drawn;
                if (!copy)
                    continue;
                const SDL_GPUBufferLocation from{.buffer = batch->gpu->sprites->handle(), .offset = 0};
                const SDL_GPUBufferLocation to{.buffer = h->samples->buffer().handle(), .offset = 0};
                SDL_CopyGPUBufferToBuffer(copy, &from, &to, batch->gpu->sprites->size(), false);
                h->camera = ctx.scene.camera;
                h->texture_key = batch->look_key;
            }
            if (copy)
                SDL_EndGPUCopyPass(copy);
        }
#endif
        view->_taa_shadow_revision = ctx.shadow_revision;
        view->_taa_coverage_key = ctx.coverage_key;
        if (ctx.velocity_drawn) {
            std::swap(view->_ao_normals, view->_taa_motion); // this frame's velocity is the next one's past
        }
    }
}

} // namespace kin::gpu
