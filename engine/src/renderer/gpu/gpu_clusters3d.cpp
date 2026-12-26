#include "gpu_device.hpp"
#include "gpu_draw3d.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"
#include "gpu_visibility3d.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <functional>
#include <kin/core/jobs.hpp>
#include <kin/platform/log.hpp>
#include <limits>
#include <string>
#include <utility>

namespace kin::gpu {

namespace {

// What a cluster of a clustered copy needs to be drawn into: the views (bit 0 the camera's, bit 1 + k the shadow
// map's or cascade k's) whose frustum its sphere touches, as the copy as a whole is tested in cull_and_upload.
struct ClusterViews {
    const GpuFrustum* camera; // null: the camera sees everything of a copy it sees
    bool caster;
    bool seen; // the copy is in the camera's view (else only the sun's)
    u8 visible;
    Vec3f down;
    const Bounds3D* area;
    const GpuFrustum* cascade_frustums;
    const GpuFrustum* slice_frustums;
    const GpuFrustum* light_frustum;
    u32 cascades;
    const shadow_reach::Ray* ray;

    u32 views(Vec3f c, f32 r) const {
        u32 mask = 0;
        if (seen && (!camera || sphere_in(*camera, c, r))) {
            mask |= 1u;
        }
        if (caster && ray) {
            shadow_reach::Sweep sweep{*ray, c, r};
            if (cascades > 1) {
                for (u32 k = 0; k < cascades; ++k)
                    if (in_cascade(visible, k) && sphere_in(cascade_frustums[k], c, r) &&
                        reach_in(slice_frustums[k], sweep))
                        mask |= 2u << k;
            } else if (sphere_in(*light_frustum, c, r) && (!camera || reach_in(*camera, sweep)))
                mask |= 2u;
        } else if (caster) {
            if (cascades > 1) {
                const f32 leave = to_leave(*area, c, down) + r;
                for (u32 k = 0; k < cascades; ++k) {
                    if (in_cascade(visible, k) && sphere_in(cascade_frustums[k], c, r) &&
                        shadow_in(slice_frustums[k], c, r, down, leave)) {
                        mask |= 2u << k;
                    }
                }
            } else if (sphere_in(*light_frustum, c, r) &&
                       (!camera || shadow_in(*camera, c, r, down, to_leave(*area, c, down) + r))) {
                mask |= 2u;
            }
        }
        return mask;
    }
    bool reaches(Vec3f c, f32 r) const { return views(c, r) != 0; }
};

} // namespace

void GpuRenderer3D::cut_clusters(FrameCtx& ctx, JobSystem* jobs) {
    const auto started = std::chrono::steady_clock::now();
    RenderDebugStats3D& stats = ctx.stats;
    const Lights3D& lights = ctx.scene.lights;
    // The copies to cut, and where they stand in the instance buffer (counted as the fill below does).
    std::size_t count = 0;
    for (const Piece& piece : _pieces) {
        DrawRef& ref = _refs[piece.ref];
        if (!ref.clustered) {
            continue;
        }
        if (ref.job_count == 0) {
            ref.job_first = static_cast<u32>(count);
        }
        const PieceResult result = piece_result(piece);
        u32 at = result.out()[0], at_extra = result.out_extra()[0];
        for (u32 i = piece.begin; i < piece.end; ++i) {
            const u8 v = _visible[piece.flat + i - piece.begin];
            if ((v & in_view_bits) == 0) {
                continue;
            }
            if (count == _cluster_jobs.size()) {
                _cluster_jobs.emplace_back();
            }
            ClusterJob& job = _cluster_jobs[count++];
            job.ref = piece.ref;
            job.copy = i;
            job.visible = v;
            job.slot = (v & camera_bit) ? at++ : at_extra++;
            job.scene_draw = static_cast<u32>(ref.draw - ctx.scenes[ref.scene]->draws().data());
            ++ref.job_count;
        }
    }
    _cluster_jobs.resize(std::max(count, _cluster_jobs.size()));
    if (count == 0) {
        return;
    }
    if (ctx.gpu_clusters) {
        cut_clusters_gpu(ctx, count);
        if (ctx.gpu_clusters) {
            return;
        }
    }
    const Vec3f down = ctx.shadows ? normalize(lights.sun.direction) * -1.0f : Vec3f{};
    const shadow_reach::Ray sun_ray{lights.shadow_area, down};
    const auto cut = [&](u32 j) {
        ClusterJob& job = _cluster_jobs[j];
        const DrawRef& ref = _refs[job.ref];
        const LodView& lod = ctx.lod[ref.scene];
        const Camera3D& camera = ctx.scenes[ref.scene]->camera;
        ClusterCutView3D view;
        view.transform = ref.instances[job.copy].transform;
        view.eye = lod.eye;
        view.forward = lod.forward;
        view.orthographic = lod.orthographic;
        view.per_unit = lod.per_unit;
        view.pixels = lod.pixels;
        view.nearest = camera.z_near;
        view.force_depth = lod.force;
        const ClusterViews cull{ref.frustum,
                                ref.caster,
                                (job.visible & camera_bit) != 0,
                                job.visible,
                                down,
                                &lights.shadow_area,
                                ctx.cascade_frustums.data(),
                                ctx.slice_frustums.data(),
                                &ctx.light_frustum,
                                ctx.cascades,
                                &sun_ray};
        thread_local std::vector<u8> seen;
        thread_local std::vector<u32> stack;
        select_clusters(*ref.mesh->clusters, view, cull, job.picks, seen, stack, &job.tested);
    };
    // Measured on the kiln (13 copies, one of them nearly all of the clusters): on workers the cut took 1.1 ms against
    // 0.8 serial, the dispatch costing more than the little work that can be shared; from a couple of dozen copies it
    // pays.
    constexpr std::size_t parallel_from_copies = 24;
    const bool parallel = jobs && count >= parallel_from_copies;
    if (parallel) {
        jobs->parallel_for(static_cast<i32>(count), [&](i32 j) { cut(static_cast<u32>(j)); });
    } else {
        for (u32 j = 0; j < count; ++j) {
            cut(j);
        }
    }

    // Runs: for each copy and view, the clusters whose view bit is set, one after another; a view that has the
    // clusters of an earlier one is that run (one cascade's casters are often the camera's).
    const u32 views = ctx.shadows ? 1 + std::max(ctx.cascades > 1 ? ctx.cascades : 1u, 1u) : 1;
    u64 total = 0;
    for (u32 j = 0; j < count; ++j) {
        ClusterJob& job = _cluster_jobs[j];
        const MeshClusters3D& hierarchy = *_refs[job.ref].mesh->clusters;
        std::array<u32, cluster_views> triangles{}, clusters{};
        for (const SelectedCluster3D& pick : job.picks) {
            for (u32 v = 0; v < views; ++v) {
                if (pick.views & (1u << v)) {
                    triangles[v] += hierarchy.clusters[pick.cluster].triangle_count;
                    ++clusters[v];
                }
            }
        }
        job.same_as.fill(0);
        for (u32 v = 0; v < views; ++v) {
            job.runs[v] = {0, triangles[v] * 3};
            for (u32 u = 0; u < v && triangles[v] > 0; ++u) {
                if (clusters[u] != clusters[v] || triangles[u] != triangles[v]) {
                    continue;
                }
                // Equal in number: the same clusters if every one with a bit has the other's too.
                bool same = true;
                for (const SelectedCluster3D& pick : job.picks) {
                    same = same && ((pick.views >> u) & 1u) == ((pick.views >> v) & 1u);
                }
                if (same) {
                    job.same_as[v] = static_cast<u8>(u + 1);
                    break;
                }
            }
            if (job.same_as[v]) {
                job.runs[v] = job.runs[job.same_as[v] - 1];
            } else if (triangles[v] > 0) {
                job.runs[v].first = static_cast<u32>(total);
                total += triangles[v] * 3ull;
            }
        }
        stats.clusters_tested += job.tested;
        stats.clusters_drawn += clusters[0];
        ++stats.cluster_copies;
    }
    u32 slots = 0;
    for (u32 j = 0; j < count; ++j) {
        slots = std::max(slots, _cluster_jobs[j].slot + 1);
    }
    _cluster_runs.resize(slots);
    for (u32 j = 0; j < count; ++j) {
        const ClusterJob& job = _cluster_jobs[j];
        _cluster_runs[job.slot] = job.runs;
    }
    const auto compacting = std::chrono::steady_clock::now();
    if (total > 0 && total * sizeof(u32) <= std::numeric_limits<u32>::max() / 2) {
        const u32 bytes = static_cast<u32>(total * sizeof(u32));
        ensure_buffer(_cluster_indices, bytes, 256 * 1024, SDL_GPU_BUFFERUSAGE_INDEX);
        const std::function<void(std::span<u8>)> fill = [&](std::span<u8> out) {
            auto* indices = reinterpret_cast<u32*>(out.data());
            const auto write = [&](u32 j) {
                const ClusterJob& job = _cluster_jobs[j];
                const MeshClusters3D& hierarchy = *_refs[job.ref].mesh->clusters;
                std::array<u32, cluster_views> at{};
                for (u32 v = 0; v < views; ++v) {
                    at[v] = job.runs[v].first;
                }
                for (const SelectedCluster3D& pick : job.picks) {
                    for (u32 v = 0; v < views; ++v) {
                        if ((pick.views & (1u << v)) && !job.same_as[v]) {
                            hierarchy.append_indices(pick.cluster, indices + at[v]);
                            at[v] += hierarchy.clusters[pick.cluster].triangle_count * 3u;
                        }
                    }
                }
            };
            if (parallel) {
                jobs->parallel_for(static_cast<i32>(count), [&](i32 j) { write(static_cast<u32>(j)); });
            } else {
                for (u32 j = 0; j < count; ++j) {
                    write(j);
                }
            }
        };
        _device->upload_storage_buffer(_cluster_indices->handle(), 0, bytes, nullptr, /*cycle=*/true, &fill);
        stats.cluster_upload_bytes = bytes;
    }
    const auto finished = std::chrono::steady_clock::now();
    stats.cluster_ms = std::chrono::duration<f64, std::milli>(finished - started).count();
    stats.cluster_upload_ms = std::chrono::duration<f64, std::milli>(finished - compacting).count();
}

namespace {

// cluster_cull.comp's Params, cluster_scan.comp's and the others' (std140).
struct CullParams {
    f32 eye[2][4];
    f32 forward[2][4];
    f32 cut[2][4];
    f32 planes[66][4];
    u32 counts[3][4];
    f32 down[4];
    f32 area_lo[4];
    f32 area_hi[4];
    u32 shadow[4];
    u32 range[4];
    u32 sizes[4];
};
// ... and cluster_cull_occ.comp's, which adds the pyramid's view-projection, its size and levels, and the pass.
struct CullParamsOcc : CullParams {
    f32 view_projection[16];
    f32 screen[4]; // x, y the pyramid's base size, z its levels, w the relative depth margin
    u32 occ[4]; // x the pass (1, 2), y where the statistics start in the counts, z the test is on, w the pixel margin
};
struct GcJob {
    u32 slot, scene_caster, visible, first_cluster;
    f32 scale;
    u32 clusters;    // its mesh's
    u32 table_first; // where they start in the chunk's table
    u32 thread_base; // this copy's first thread in its dispatch
};
static_assert(sizeof(GcJob) == 32);

// The most clusters x views the scan handles (its blocks are one dispatch of at most 65535 groups).
constexpr u64 max_gpu_cut_elements = 60'000'000;
// Threads of a group in the cull and gather shaders, and the dispatch's width in groups (a row may not pass 65535).
constexpr u32 gc_threads = 64;
constexpr u32 gc_row = 32768;
// Workgroups that gather one mesh's chosen clusters: each takes every n-th (a few thousand clusters are chosen of tens
// of thousands).
constexpr u32 gather_groups = 512;

void dispatch_rows(SDL_GPUComputePass* pass, u64 groups, u32& row) {
    if (groups == 0) {
        return;
    }
    row = static_cast<u32>(std::min<u64>(groups, gc_row));
    SDL_DispatchGPUCompute(pass, row, static_cast<u32>((groups + row - 1) / std::max(row, 1u)), 1);
}

} // namespace

SDL_GPUBuffer* GpuRenderer3D::cluster_index_buffer(u32 set) const {
    return _gc.active && _gcb[set].indices ? _gcb[set].indices->handle()
           : _cluster_indices              ? _cluster_indices->handle()
                                           : nullptr;
}

// The GPU cut's set-up on the CPU: the copies to cut as a table, the sizes of the buffers; the compute is recorded by
// cluster_pass_gpu once the frame's command buffer exists. Clears ctx.gpu_clusters when it cannot (the CPU then cuts).
void GpuRenderer3D::cut_clusters_gpu(FrameCtx& ctx, std::size_t count) {
    const auto started = std::chrono::steady_clock::now();
    RenderDebugStats3D& stats = ctx.stats;
    GcFrame& gc = _gc;
    gc.active = false;
    gc.dispatches.clear();
    gc.bases.clear();
    const u32 views = ctx.shadows ? 1 + std::max(ctx.cascades > 1 ? ctx.cascades : 1u, 1u) : 1;
    // Copies of meshes in one chunk go together (one dispatch covers them): the copies sorted by chunk, keeping their
    // order within it, so that a draw's copies stay one run.
    for (std::size_t j = 0; j < count; ++j) {
        if (!_refs[_cluster_jobs[j].ref].mesh->chunk) {
            ctx.gpu_clusters = false; // a mesh made without the GPU's chunk
            return;
        }
        _refs[_cluster_jobs[j].ref].job_count = 0;
    }
    std::stable_sort(_cluster_jobs.begin(), _cluster_jobs.begin() + static_cast<std::ptrdiff_t>(count),
                     [&](const ClusterJob& a, const ClusterJob& b) {
                         return _refs[a.ref].mesh->chunk->id < _refs[b.ref].mesh->chunk->id;
                     });
    u64 clusters = 0, bound = 0;
    gc.job_data.resize(count * sizeof(GcJob));
    auto* jobs = reinterpret_cast<GcJob*>(gc.job_data.data());
    for (std::size_t j = 0; j < count; ++j) {
        const ClusterJob& job = _cluster_jobs[j];
        DrawRef& ref = _refs[job.ref];
        if (ref.job_count++ == 0) {
            ref.job_first = static_cast<u32>(j);
        }
        const MeshClusters3D& hierarchy = *ref.mesh->clusters;
        const u32 per_copy = static_cast<u32>(hierarchy.clusters.size());
        if (gc.dispatches.empty() || gc.dispatches.back().chunk != ref.mesh->chunk.get()) {
            gc.dispatches.push_back(
                {ref.mesh->chunk.get(), static_cast<u32>(j), 0, 0, static_cast<u32>(clusters), 0, 0});
        }
        GcDispatch& d = gc.dispatches.back();
        const Mat4f& transform = ref.instances[job.copy].transform;
        jobs[j] = {job.slot,
                   ref.scene | (ref.caster ? 0x100u : 0u),
                   job.visible,
                   static_cast<u32>(clusters),
                   cluster_scale_of(transform),
                   per_copy,
                   ref.mesh->table_first,
                   d.threads};
        ++d.jobs;
        d.threads += per_copy;
        gc.bases.push_back(static_cast<u32>(clusters));
        clusters += per_copy;
        bound += hierarchy.leaf_triangles;
    }
    if (clusters * views + 1 > max_gpu_cut_elements) {
        ctx.gpu_clusters = false;
        return;
    }
    // Each dispatch's queue of chosen elements has room for all of its (view, cluster)s, one after another in `chosen`.
    u64 queued = 0;
    for (GcDispatch& d : gc.dispatches) {
        d.queue = static_cast<u32>(queued);
        d.queue_size = d.threads * views;
        queued += d.queue_size;
    }
    const u64 room = std::clamp<u64>(std::min<u64>(ctx.scene.lod.max_cluster_triangles, bound * views), 1, 100'000'000);
    try {
        const u32 job_bytes = static_cast<u32>(count * sizeof(GcJob));
        ensure_buffer(_gc_jobs, job_bytes, 4096, SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ);
        _device->upload_storage_buffer(_gc_jobs->handle(), 0, job_bytes, gc.job_data.data(), /*cycle=*/true);
        const u64 elements = clusters * views + 1;
        constexpr SDL_GPUBufferUsageFlags read_write =
            SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
        ensure_buffer(_gcb[0].scan, static_cast<u32>(elements * 4), 64 * 1024, read_write);
        ensure_buffer(_gcb[0].blocks, static_cast<u32>(((elements + 1023) / 1024) * 4), 4096, read_write);
        ensure_buffer(_gcb[0].args, static_cast<u32>(views * count * 20), 4096,
                      SDL_GPU_BUFFERUSAGE_INDIRECT | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE);
        ensure_buffer(_gcb[0].list, static_cast<u32>(queued * 4), 64 * 1024, SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE);
        // The counters (eight statistics, then a queue's length each), zeroed by the upload.
        const u32 counts_bytes = static_cast<u32>((8 + gc.dispatches.size()) * 4);
        ensure_buffer(_gcb[0].counts, counts_bytes, 1024,
                      SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE);
        gc.zeros.assign(counts_bytes, 0);
        _device->upload_storage_buffer(_gcb[0].counts->handle(), 0, counts_bytes, gc.zeros.data(), /*cycle=*/true);
        ensure_buffer(_gcb[0].indices, static_cast<u32>(room * 12), 1024 * 1024,
                      SDL_GPU_BUFFERUSAGE_INDEX | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE);
        gc.table_bytes = job_bytes;
        gc.occlusion = false;
        if (ctx.occlusion) {
            // Lod3D::occlusion (G3d). The history of which clusters showed last frame has a word for each cluster of
            // each copy of each clustered draw of the scene, in the order of the draws; a draw that comes or goes (or a
            // mesh or a count that changes) makes a new layout, and a new layout starts from nothing showing (the first
            // pass then draws nothing and the second tests everything, as in a first frame). A stale history costs
            // speed, never a wrong picture.
            GpuView3D& view = *ctx.view;
            std::vector<GpuView3D::OccRegion> layout;
            u64 words = 0;
            for (DrawRef& ref : _refs) {
                if (!ref.clustered || ref.scene != 0) {
                    continue;
                }
                const u32 per_copy = static_cast<u32>(ref.mesh->clusters->clusters.size());
                layout.push_back({0, static_cast<u32>(ref.draw - ctx.scenes[0]->draws().data()), ref.mesh->serial,
                                  ref.draw->count, per_copy});
                ref.hist_first = static_cast<u32>(std::min<u64>(words, ~0u));
                words += static_cast<u64>(ref.draw->count) * per_copy;
            }
            constexpr u64 max_history_words = 32'000'000;
            if (words == 0 || words > max_history_words) {
                // No clustered draw in the scene itself (the overlay's are never tested): nothing to test, so off
                // without a word.
                if (words != 0) {
                    warn_once(
                        _occlusion_history_warned,
                        "3D: occlusion culling: too many clusters in the scene's copies for the history (32 M): off");
                }
                ctx.occlusion = false;
                ctx.occlusion_said = true; // cull_and_upload's line is for the other reasons
            } else {
                const u32 history_bytes = static_cast<u32>(words * 4);
                const bool same = layout == view._occ_layout && !view._occ_reset && view._occ_history[0] &&
                                  view._occ_history[1] && view._occ_words == words;
                if (!same) {
                    constexpr SDL_GPUBufferUsageFlags read_write =
                        SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
                    for (std::shared_ptr<GpuBuffer>& h : view._occ_history) {
                        if (!h || h->size() < history_bytes) {
                            h = std::make_shared<GpuBuffer>(
                                _device->create_buffer(read_write, nullptr, std::max(history_bytes, 1024u)));
                        }
                        _device->upload_storage_buffer(h->handle(), 0, history_bytes, nullptr, /*cycle=*/false);
                    }
                    view._occ_layout = std::move(layout);
                    view._occ_words = static_cast<u32>(words);
                    view._occ_reset = false;
                    view._occ_read = 0;
                }
                gc.job_history.resize(count);
                for (std::size_t j = 0; j < count; ++j) {
                    const ClusterJob& job = _cluster_jobs[j];
                    const DrawRef& ref = _refs[job.ref];
                    gc.job_history[j] =
                        ref.hist_first + job.copy * static_cast<u32>(ref.mesh->clusters->clusters.size());
                }
                ensure_buffer(_gc_job_history, static_cast<u32>(count * 4), 4096,
                              SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ);
                _device->upload_storage_buffer(_gc_job_history->handle(), 0, static_cast<u32>(count * 4),
                                               gc.job_history.data(), /*cycle=*/true);
                // The second pass: the camera's view alone, so queues and rooms for one view.
                gc.dispatches_second = gc.dispatches;
                u64 queued_second = 0;
                for (GcDispatch& d : gc.dispatches_second) {
                    d.queue = static_cast<u32>(queued_second);
                    d.queue_size = d.threads;
                    queued_second += d.queue_size;
                }
                const u64 room_second =
                    std::clamp<u64>(std::min<u64>(ctx.scene.lod.max_cluster_triangles, bound), 1, 100'000'000);
                constexpr SDL_GPUBufferUsageFlags read_write =
                    SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE;
                GcBuffers& second = _gcb[1];
                ensure_buffer(second.scan, static_cast<u32>((clusters + 1) * 4), 64 * 1024, read_write);
                ensure_buffer(second.blocks, static_cast<u32>(((clusters + 1 + 1023) / 1024) * 4), 4096, read_write);
                ensure_buffer(second.args, static_cast<u32>(count * 20), 4096,
                              SDL_GPU_BUFFERUSAGE_INDIRECT | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE);
                ensure_buffer(second.list, static_cast<u32>(queued_second * 4), 64 * 1024,
                              SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE);
                // The counters, and after the queues' lengths four statistics (clusters and triangles occluded, then
                // wasted).
                const u32 second_counts = static_cast<u32>((8 + gc.dispatches_second.size() + 4) * 4);
                ensure_buffer(second.counts, second_counts, 1024, read_write);
                gc.zeros.assign(second_counts, 0);
                _device->upload_storage_buffer(second.counts->handle(), 0, second_counts, gc.zeros.data(),
                                               /*cycle=*/true);
                ensure_buffer(second.indices, static_cast<u32>(room_second * 12), 1024 * 1024,
                              SDL_GPU_BUFFERUSAGE_INDEX | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE);
                gc.room_second = static_cast<u32>(room_second);
                gc.occlusion = true;
            }
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the cluster cut in compute could not allocate: the CPU cuts",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        ctx.gpu_clusters = false;
        return;
    }
    gc.active = true;
    gc.jobs = static_cast<u32>(count);
    gc.views = views;
    gc.clusters = static_cast<u32>(clusters);
    gc.room = static_cast<u32>(room);
    stats.cluster_gpu = true;
    stats.cluster_copies = gc.jobs;
    stats.cluster_upload_bytes = gc.table_bytes;
    stats.clusters_tested = clusters;
    stats.cluster_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - started).count();
}

// The depth pyramid of Lod3D::occlusion from a single-sample depth (the pre-pass's, or the occluder pass's): a first
// level a quarter of the depth's size (4 x 4 pixels a texel), then each half the one before until a level is at most 2
// x 2, the farthest depth (reverse Z: the smallest) of what it covers. A pass makes the first level and a pass each
// four more.
bool GpuRenderer3D::ensure_pyramid(GpuView3D& view, u32 w, u32 h,
                                   std::array<std::pair<u32, u32>, GpuView3D::max_hiz_levels>& size, u32& levels) {
    levels = 0;
    for (u32 lw = (w + 3) / 4, lh = (h + 3) / 4;; lw = (lw + 1) / 2, lh = (lh + 1) / 2) {
        size[levels++] = {lw, lh};
        if ((lw <= 2 && lh <= 2) || levels == GpuView3D::max_hiz_levels) {
            break;
        }
    }
    if (view._hiz_levels != levels || !view._hiz[0] || view._hiz[0].width() != size[0].first ||
        view._hiz[0].height() != size[0].second) {
        try {
            view._hiz = {};
            for (u32 i = 0; i < levels; ++i) {
                view._hiz[i] =
                    _device->create_target(size[i].first, size[i].second, hiz_format,
                                           SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
            }
            view._hiz_levels = levels;
        } catch (const std::exception& e) {
            KIN_LOG_WARN_F("render", "3D: occlusion culling: the depth pyramid could not be made",
                           (LogFields{{.name = "reason", .value = e.what()}}));
            view._hiz = {};
            view._hiz_levels = 0;
            return false;
        }
    }
    return true;
}

bool GpuRenderer3D::build_depth_pyramid(FrameCtx& ctx, const GpuTexture& depth) {
    GpuView3D& view = *ctx.view;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    ctx.occlusion_tests = false;
    const u32 w = depth.width(), h = depth.height();
    std::array<std::pair<u32, u32>, GpuView3D::max_hiz_levels> size{};
    u32 levels = 0;
    if (!ensure_pyramid(view, w, h, size, levels)) {
        return false;
    }
    u32 dispatches = 0;
    const SDL_GPUTextureSamplerBinding source{depth.handle(), _point_sampler};
    const u32 first[4] = {w, h, size[0].first, size[0].second};
    if (!compute_pass(commands, _hiz_depth_pipeline, view._hiz[0],
                      std::span<const SDL_GPUTextureSamplerBinding>{&source, 1}, first, sizeof(first))) {
        return false;
    }
    ++dispatches;
    for (u32 base = 0; base + 1 < levels; base += 4) {
        SDL_GPUStorageTextureReadWriteBinding out[4];
        u32 sizes[20] = {};
        sizes[0] = size[base].first;
        sizes[1] = size[base].second;
        for (u32 k = 0; k < 4; ++k) {
            const u32 i = base + 1 + k;
            const bool real = i < levels;
            out[k] = {real ? view._hiz[i].handle() : _hiz_spare[k].handle(), 0, 0, false};
            sizes[4 * (k + 1)] = real ? size[i].first : 0;
            sizes[4 * (k + 1) + 1] = real ? size[i].second : 0;
        }
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, out, 4, nullptr, 0);
        if (!pass) {
            return false;
        }
        const SDL_GPUTextureSamplerBinding level{view._hiz[base].handle(), _point_sampler};
        SDL_BindGPUComputePipeline(pass, _hiz_reduce_pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, &level, 1);
        SDL_PushGPUComputeUniformData(commands, 0, sizes, sizeof(sizes));
        SDL_DispatchGPUCompute(pass, (size[base].first + 15) / 16, (size[base].second + 15) / 16, 1);
        SDL_EndGPUComputePass(pass);
        ++dispatches;
    }
    ctx.stats.occlusion_dispatches += dispatches;
    ctx.stats.occlusion_levels = levels;
    ctx.occlusion_tests = true;
    return true;
}

// Lod3D::occlusion without a pre-pass: the frame's opaque meshes (and the first pass's clusters) into a depth of their
// own, the pyramid from it, and the second pass of the cut. With a pre-pass, prepass() does this between its two
// halves.
void GpuRenderer3D::ensure_occluder_depth(GpuView3D& view) {
    const u32 w = static_cast<u32>(view._size.x), h = static_cast<u32>(view._size.y);
    if (!view._occ_depth || view._occ_depth.width() != w || view._occ_depth.height() != h) {
        try {
            view._occ_depth = _device->create_target(
                w, h, _ao_depth_format, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        } catch (const std::exception& e) {
            KIN_LOG_WARN_F("render", "3D: occlusion culling: the occluder depth could not be made",
                           (LogFields{{.name = "reason", .value = e.what()}}));
            view._occ_depth = {};
        }
    }
}

void GpuRenderer3D::occluder_pass(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    SDL_GPUBuffer* storage = ctx.storage;
    bool drawn = false;
    ensure_occluder_depth(*view);
    if (view->_occ_depth) {
        const SDL_GPUDepthStencilTargetInfo depth =
            depth_target(view->_occ_depth.handle(), SDL_GPU_STOREOP_STORE, /*cycle=*/true);
        if (SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(commands, nullptr, 0, &depth)) {
            drawn = true;
            set_viewport(pass, view->_size.x, view->_size.y);
            DrawUniforms u{};
            std::memcpy(u.view_projection, ctx.drawn[0].m, sizeof(u.view_projection));
            put_clip(u.clip, ctx.scenes[0]); // (what is behind a mirror hides nothing in its reflection)
            put_hidden(u.first, ctx.scenes[0]);
            // the shadow vertex shaders' second buffer is a list this does not use; a skinned copy's also read the
            // joints
            const std::array<SDL_GPUBuffer*, 4> buffers{storage, storage, ctx.joints, ctx.joint_offsets};
            DrawBinder binder{pass};
            for (const u32 index : _order) {
                const DrawRef& ref = _refs[index];
                if (ref.scene != 0 || pass_of(ref.draw->material) != Pass::Opaque ||
                    dynamic_cast<const GpuMaterialShader3D*>(ref.draw->material.shader.backend().get())) {
                    continue; // a shader of its own may discard where the pyramid would take the mesh for solid
                }
                if (ref.skinned && (!ctx.joints || !ctx.joint_offsets)) {
                    continue;
                }
                const Material3D& occluder = ref.draw->material;
                const bool cutout = occluder.blend == Blend3D::Mask;
                SDL_GPUGraphicsPipeline* p =
                    pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, !occluder.double_sided, Pass::Occluder, cutout, nullptr,
                             false, ref.skinned, false, false, Unlit::Off, false, pass_surface(occluder));
                if (!p) {
                    continue;
                }
                binder.bind_pipeline(p, buffers.data(), ref.skinned ? 4 : 2);
                if (ref.clustered && !cluster_index_buffer(0)) {
                    continue;
                }
                binder.bind_mesh(ref.mesh, ref.clustered ? cluster_index_buffer(0) : nullptr);
                if (ref.skinned) {
                    binder.bind_skin(ref.mesh);
                }
                if (cutout) {
                    bind_cutout(commands, pass, occluder);
                }
                bind_offset(commands, pass, occluder, ref.skinned);
                if (ref.clustered) {
                    draw_cluster_indirect(ref, commands, pass, u, 0, 0); // the first pass's clusters
                    continue;
                }
                for (u32 l = 0; l < ref.levels; ++l) {
                    if (ref.level_seen[l] == 0) {
                        continue;
                    }
                    u.first[0] = ref.level_first[l];
                    u.first[1] = 0;
                    SDL_PushGPUVertexUniformData(commands, 0, &u, sizeof(u));
                    (void)binder.draw(ref.mesh->levels[l].index_count, ref.level_seen[l],
                                      ref.mesh->levels[l].first_index);
                }
            }
            SDL_EndGPURenderPass(pass);
        }
    }
    if (drawn) {
        build_depth_pyramid(ctx, view->_occ_depth);
    }
    cluster_pass_gpu(ctx, 2);
}

void GpuRenderer3D::cluster_pass_gpu(FrameCtx& ctx, u32 phase) {
    GcFrame& gc = _gc;
    if (!ctx.gpu_clusters || !gc.active || !ctx.storage) {
        return;
    }
    const auto started = std::chrono::steady_clock::now();
    SDL_GPUCommandBuffer* commands = ctx.commands;
    const Lights3D& lights = ctx.scene.lights;
    GpuView3D& view = *ctx.view;
    const bool occ = phase != 0;
    // Set 0 is the whole cut (all views); with occlusion, phase 1 makes it (its camera view the first pass's: what
    // showed last frame) and phase 2 makes set 1: the camera's view alone, the rest tested against the pyramid.
    const u32 set = phase == 2 ? 1u : 0u;
    GcBuffers& buf = _gcb[set];
    const std::vector<GcDispatch>& plan = phase == 2 ? gc.dispatches_second : gc.dispatches;
    const u32 views = phase == 2 ? 1u : gc.views;
    const u32 room = phase == 2 ? gc.room_second : gc.room;
    CullParamsOcc p{};
    for (u32 s = 0; s < 2; ++s) {
        if (!ctx.scenes[s]) {
            continue;
        }
        const LodView& lod = ctx.lod[s];
        const Camera3D& camera = ctx.scenes[s]->camera;
        const f32 eye[4] = {lod.eye.x, lod.eye.y, lod.eye.z, camera.z_near};
        const f32 forward[4] = {lod.forward.x, lod.forward.y, lod.forward.z, lod.orthographic ? 1.0f : 0.0f};
        const f32 cut[4] = {lod.per_unit, lod.pixels, static_cast<f32>(lod.force), ctx.scenes[s]->cull ? 1.0f : 0.0f};
        std::memcpy(p.eye[s], eye, sizeof(eye));
        std::memcpy(p.forward[s], forward, sizeof(forward));
        std::memcpy(p.cut[s], cut, sizeof(cut));
    }
    const auto put_frustum = [&](u32 f, const GpuFrustum& frustum) {
        // Six a view at most.
        const u32 count = std::min(frustum.count, 6u);
        for (u32 k = 0; k < count; ++k) {
            const Vec4f& plane = frustum.planes[k];
            const f32 v[4] = {plane.x, plane.y, plane.z, plane.w};
            std::memcpy(p.planes[f * 6 + k], v, sizeof(v));
        }
        p.counts[f >> 2][f & 3] = count;
    };
    for (u32 s = 0; s < 2; ++s) {
        if (ctx.scenes[s]) {
            // Without the camera's clip plane: one set of planes cuts every draw's clusters, those the plane does not
            // clip (DrawClip3D::whole) too. The vertex shaders clip the rest.
            put_frustum(s, ctx.whole_frustums[s]);
        }
    }
    for (u32 k = 0; k < ctx.cascades && ctx.cascades > 1; ++k) {
        put_frustum(2 + k, ctx.cascade_frustums[k]);
        put_frustum(6 + k, ctx.slice_frustums[k]);
    }
    put_frustum(10, ctx.light_frustum);
    if (ctx.shadows) {
        const Vec3f down = normalize(lights.sun.direction) * -1.0f;
        const f32 d[4] = {down.x, down.y, down.z, 0.0f};
        std::memcpy(p.down, d, sizeof(d));
    }
    const Bounds3D& area = lights.shadow_area;
    const f32 lo[4] = {area.min.x, area.min.y, area.min.z, 0.0f}, hi[4] = {area.max.x, area.max.y, area.max.z, 0.0f};
    std::memcpy(p.area_lo, lo, sizeof(lo));
    std::memcpy(p.area_hi, hi, sizeof(hi));
    p.shadow[0] = ctx.cascades;
    p.shadow[1] = ctx.shadows ? 1u : 0u;
    const Occlusion3D& setting = ctx.scene.lod.occlusion;
    if (occ) {
        std::memcpy(p.view_projection, ctx.drawn[0].m, sizeof(p.view_projection));
        const f32 screen[4] = {static_cast<f32>(view._size.x), static_cast<f32>(view._size.y),
                               static_cast<f32>(view._hiz_levels), std::clamp(setting.depth_margin, 0.0f, 0.5f)};
        std::memcpy(p.screen, screen, sizeof(screen));
        p.occ[0] = phase;
        p.occ[1] = 8 + static_cast<u32>(plan.size());
        p.occ[2] = phase == 2 && ctx.occlusion_tests ? 1u : 0u;
        p.occ[3] = std::min(setting.pixel_margin, 64u);
    }
    const u32 jobs = gc.jobs, total = gc.clusters;
    const u64 elements = static_cast<u64>(total) * views;
    u32 dispatches = 0;
    u32 row = 0;

    // The cull: a count of triangles a (view, cluster), 0 where not drawn.
    {
        SDL_GPUStorageBufferReadWriteBinding rw[4] = {
            {buf.scan->handle(), /*cycle=*/true}, {buf.list->handle(), true}, {buf.counts->handle(), false}, {}};
        u32 rw_count = 3;
        if (occ) {
            rw[3] = {view._occ_history[view._occ_read ^ 1]->handle(), false};
            rw_count = 4;
        }
        if (SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, rw, rw_count)) {
            SDL_BindGPUComputePipeline(pass, occ ? _gc_cull_occ : _gc_cull);
            if (occ) {
                // The pyramid's levels (all of them dummies in the first pass, which does not look at it).
                SDL_GPUTextureSamplerBinding levels[GpuView3D::max_hiz_levels];
                for (u32 i = 0; i < GpuView3D::max_hiz_levels; ++i) {
                    const bool have = phase == 2 && ctx.occlusion_tests && i < view._hiz_levels;
                    levels[i] = {have ? view._hiz[i].handle() : _owner->_white.handle(),
                                 have ? _point_sampler : _owner->_sampler_linear};
                }
                SDL_BindGPUComputeSamplers(pass, 0, levels, GpuView3D::max_hiz_levels);
            }
            u32 number = 0;
            for (const GcDispatch& d : plan) {
                SDL_GPUBuffer* ro[5] = {d.chunk->table, _gc_jobs->handle(), ctx.storage,
                                        occ ? _gc_job_history->handle() : nullptr,
                                        occ ? view._occ_history[view._occ_read]->handle() : nullptr};
                SDL_BindGPUComputeStorageBuffers(pass, 0, ro, occ ? 5 : 3);
                const u64 threads = d.threads;
                p.range[0] = d.first_job;
                p.range[1] = 0;
                p.range[2] = d.jobs;
                p.range[3] = d.threads;
                p.sizes[0] = total;
                p.sizes[1] = views;
                p.sizes[2] = gc_row;
                p.sizes[3] = number++;
                p.shadow[2] = d.queue;
                SDL_PushGPUComputeUniformData(commands, 0, &p, occ ? sizeof(CullParamsOcc) : sizeof(CullParams));
                dispatch_rows(pass, (threads + gc_threads - 1) / gc_threads, row);
                ++dispatches;
            }
            SDL_EndGPUComputePass(pass);
        }
    }
    // The scan: block sums, their scan, the blocks scanned and offset.
    const u32 blocks = static_cast<u32>((elements + 1 + 1023) / 1024);
    for (u32 mode = 0; mode < 3; ++mode) {
        const SDL_GPUStorageBufferReadWriteBinding rw[2] = {{buf.scan->handle(), false},
                                                            {buf.blocks->handle(), mode == 0}};
        if (SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, rw, 2)) {
            SDL_BindGPUComputePipeline(pass, _gc_scan);
            const u32 u[4] = {mode, static_cast<u32>(elements), blocks, 0};
            SDL_PushGPUComputeUniformData(commands, 0, u, sizeof(u));
            SDL_DispatchGPUCompute(pass, mode == 1 ? 1 : blocks, 1, 1);
            SDL_EndGPUComputePass(pass);
            ++dispatches;
        }
    }
    // The indirect arguments: each (view, copy)'s run of the gathered indices.
    {
        const SDL_GPUStorageBufferReadWriteBinding rw{buf.args->handle(), true};
        if (SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, &rw, 1)) {
            SDL_BindGPUComputePipeline(pass, _gc_args);
            SDL_GPUBuffer* ro[2] = {_gc_jobs->handle(), buf.scan->handle()};
            SDL_BindGPUComputeStorageBuffers(pass, 0, ro, 2);
            const u32 u[8] = {jobs, views, total, room, gc_row, 0, 0, 0};
            SDL_PushGPUComputeUniformData(commands, 0, u, sizeof(u));
            dispatch_rows(pass, (static_cast<u64>(jobs) * views + gc_threads - 1) / gc_threads, row);
            SDL_EndGPUComputePass(pass);
            ++dispatches;
        }
    }
    // The gather: each chosen cluster's indices to their place.
    {
        const SDL_GPUStorageBufferReadWriteBinding rw[2] = {{buf.indices->handle(), true},
                                                            {buf.counts->handle(), false}};
        if (SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, rw, 2)) {
            SDL_BindGPUComputePipeline(pass, _gc_gather);
            u32 number = 0;
            for (const GcDispatch& d : plan) {
                SDL_GPUBuffer* ro[5] = {d.chunk->table, d.chunk->indices, buf.scan->handle(), buf.list->handle(),
                                        _gc_jobs->handle()};
                SDL_BindGPUComputeStorageBuffers(pass, 0, ro, 5);
                const u32 groups = std::min(gather_groups, d.queue_size);
                const u32 u[8] = {number++, d.queue, jobs, room, total, 0, groups, 0};
                SDL_PushGPUComputeUniformData(commands, 0, u, sizeof(u));
                SDL_DispatchGPUCompute(pass, groups, 1, 1);
                ++dispatches;
            }
            SDL_EndGPUComputePass(pass);
        }
    }
    ctx.stats.cluster_dispatches += dispatches;
    ctx.stats.cluster_ms += std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - started).count();
    if (phase == 2) {
        ctx.occlusion_second = true;
    }
}

// Waits for the GPU (as pick does) and reads the cut's counters.
void GpuRenderer3D::read_cluster_stats(FrameCtx& ctx) {
    if (!_gc.active || !_gcb[0].counts) {
        return;
    }
    if (_owner->_frame) {
        _owner->flush_to_frame();
        _owner->_frame->submit();
        _owner->end_frame();
    }
    std::vector<u8> bytes;
    if (!_device->read_buffer(_gcb[0].counts->handle(), 0, 24, bytes) || bytes.size() < 24) {
        return;
    }
    u32 v[6];
    std::memcpy(v, bytes.data(), sizeof(v));
    RenderDebugStats3D& stats = ctx.stats;
    bool complete = true;
    stats.clusters_drawn = v[0];
    stats.triangles += v[1]; // the main pass counted the meshes that are not cut
    stats.cluster_overflow = v[2];
    stats.cluster_triangles_all = v[5];
    if (ctx.occlusion && ctx.occlusion_second) {
        // The second pass's clusters (set 1) add to the camera's; its four statistics follow the queues' lengths.
        const u32 words = 8 + static_cast<u32>(_gc.dispatches_second.size()) + 4;
        std::vector<u8> second;
        if (_device->read_buffer(_gcb[1].counts->handle(), 0, words * 4, second) && second.size() >= words * 4u) {
            std::vector<u32> w(words);
            std::memcpy(w.data(), second.data(), words * 4);
            stats.clusters_first_pass = v[0];
            stats.clusters_drawn += w[0];
            stats.triangles += w[1];
            stats.cluster_overflow += w[2];
            stats.cluster_triangles_all += w[5];
            const u32 at = 8 + static_cast<u32>(_gc.dispatches_second.size());
            stats.clusters_occluded = w[at];
            stats.triangles_occluded = w[at + 1];
            stats.clusters_wasted = w[at + 2];
            stats.triangles_wasted = w[at + 3];
        } else
            complete = false;
    }
    stats.triangles_complete = complete;
    if (stats.cluster_overflow > 0 && !_gc_overflow_warned) {
        _gc_overflow_warned = true;
        KIN_LOG_WARN_F("render", "3D: the cluster cut passed Lod3D::max_cluster_triangles: some clusters are not drawn",
                       (LogFields{{.name = "dropped_clusters", .value = std::to_string(v[2])},
                                  {.name = "dropped_triangles", .value = std::to_string(v[3])},
                                  {.name = "room", .value = std::to_string(_gc.room)}}));
    }
}

bool GpuRenderer3D::read_cluster_draws(IViewBackend3D&, std::vector<ClusterDraw3D>& out) {
    out.clear();
    if (!_gc.active || !_gcb[0].args) {
        return false;
    }
    if (_owner->_frame) {
        _owner->flush_to_frame();
        _owner->_frame->submit();
        _owner->end_frame();
    }
    // With Lod3D::occlusion the second pass's draws (the camera's view, view 0) follow the first set's.
    for (u32 set = 0; set < (_gc.occlusion ? 2u : 1u); ++set) {
        const u32 views = set == 0 ? _gc.views : 1u;
        const u32 count = views * _gc.jobs;
        std::vector<u8> bytes;
        if (!_device->read_buffer(_gcb[set].args->handle(), 0, count * 20, bytes) || bytes.size() < count * 20u) {
            return false;
        }
        for (u32 i = 0; i < count; ++i) {
            u32 a[5];
            std::memcpy(a, bytes.data() + i * 20u, sizeof(a));
            out.push_back({i / _gc.jobs, i % _gc.jobs, a[0], a[2], a[4]});
        }
    }
    return true;
}

bool GpuRenderer3D::read_cluster_picks(IViewBackend3D&, std::vector<ClusterPick3D>& out) {
    out.clear();
    if (!_gc.active || !_gcb[0].scan) {
        return false;
    }
    if (_owner->_frame) {
        _owner->flush_to_frame();
        _owner->_frame->submit();
        _owner->end_frame();
    }
    // With Lod3D::occlusion the second pass's clusters (set 1, the camera's view) are read too.
    for (u32 set = 0; set < (_gc.occlusion ? 2u : 1u); ++set) {
        const u32 views = set == 0 ? _gc.views : 1u;
        const u32 room = set == 0 ? _gc.room : _gc.room_second;
        const u64 elements = static_cast<u64>(_gc.clusters) * views;
        std::vector<u8> bytes;
        if (!_device->read_buffer(_gcb[set].scan->handle(), 0, static_cast<u32>((elements + 1) * 4), bytes) ||
            bytes.size() < (elements + 1) * 4) {
            return false;
        }
        std::vector<u32> scan(elements + 1);
        std::memcpy(scan.data(), bytes.data(), scan.size() * 4);
        u32 job = 0;
        for (u64 e = 0; e < elements; ++e) {
            const u32 n = scan[e + 1] - scan[e];
            if (n == 0 || static_cast<u64>(scan[e]) + n > room) {
                continue;
            }
            const u32 view = static_cast<u32>(e / _gc.clusters), g = static_cast<u32>(e % _gc.clusters);
            while (job + 1 < _gc.jobs && _gc.bases[job + 1] <= g) {
                ++job;
            }
            while (job > 0 && _gc.bases[job] > g) {
                --job;
            }
            const ClusterJob& j = _cluster_jobs[job];
            out.push_back({_refs[j.ref].scene, j.scene_draw, j.copy, view, g - _gc.bases[job]});
        }
    }
    return true;
}

} // namespace kin::gpu
