#include "gpu_renderer3d.hpp"

#include "gpu_atmosphere3d.hpp"
#include "gpu_device.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_light_maps3d.hpp"
#include "gpu_lighting3d.hpp"
#include "gpu_material3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_visibility3d.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <kin/platform/log.hpp>
#include <kin/render3d/frame_graph3d.hpp>
#include <kin/render3d/shadow_cascades3d.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace kin::gpu {

Texture GpuView3D::texture() const {
    return Texture{_resolved};
}

GpuSharedFence::~GpuSharedFence() {
    if (fence && device && *device) {
        SDL_WaitForGPUFences(*device, true, &fence, 1);
        SDL_ReleaseGPUFence(*device, fence);
    }
}

bool GpuSharedFence::signaled() const {
    return !fence || !device || !*device || SDL_QueryGPUFence(*device, fence);
}

GpuExposureReadback::~GpuExposureReadback() {
    fence.reset(); // (waits, if this is its last holder and the GPU is not done)
    if (transfer && device && *device)
        SDL_ReleaseGPUTransferBuffer(*device, transfer);
}

bool GpuExposureReadback::poll() {
    if (!fence || !device || !*device)
        return recorded;
    if (!fence->signaled())
        return true;
    fence.reset();
    if (const auto* mapped = static_cast<const f32*>(SDL_MapGPUTransferBuffer(*device, transfer, false))) {
        const f32 exposure = mapped[1]; // ev, exposure, target, pad
        SDL_UnmapGPUTransferBuffer(*device, transfer);
        if (std::isfinite(exposure) && exposure > 0)
            value = exposure;
    }
    return false;
}

std::optional<f32> GpuRenderer3D::read_exposure(IViewBackend3D& base) {
    auto* view = dynamic_cast<GpuView3D*>(&base);
    if (!view || !view->_post._exposure_read)
        return std::nullopt;
    view->_post._exposure_read->poll();
    return view->_post._exposure_read->value;
}

void GpuRenderer3D::on_frame_submitted() {
    // Auto exposure's copies recorded in the frame just submitted: one fence after it says when they can be read.
    if (!_post._exposure_unfenced.empty()) {
        std::erase_if(_post._exposure_unfenced, [](const auto& weak) { return weak.expired(); });
        if (!_post._exposure_unfenced.empty()) {
            if (auto* commands = SDL_AcquireGPUCommandBuffer(_device->handle())) {
                if (SDL_GPUFence* raw = SDL_SubmitGPUCommandBufferAndAcquireFence(commands)) {
                    const auto fence = std::make_shared<GpuSharedFence>(_device->shared(), raw);
                    for (const auto& weak : _post._exposure_unfenced)
                        if (auto read = weak.lock()) {
                            read->fence = fence;
                            read->recorded = false;
                        }
                    _post._exposure_unfenced.clear();
                }
            }
        }
    }
    if (!_mesh_buffers || !_mesh_buffers->pending())
        return;
    // An independent fence following the submitted draws/uploads. The frame timer owns its own fence; neither may be
    // released while unsignalled. This empty command does not mark an earlier start for the device's frame timer.
    auto* commands = SDL_AcquireGPUCommandBuffer(_device->handle());
    if (!commands)
        throw std::runtime_error(std::string{"mesh retirement command failed: "} + SDL_GetError());
    auto* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    if (!fence)
        throw std::runtime_error(std::string{"mesh retirement fence failed: "} + SDL_GetError());
    _mesh_buffers->seal(fence);
}

bool GpuRenderer3D::ensure_drawn_targets(GpuView3D& view) {
    const u32 w = static_cast<u32>(view._size.x), h = static_cast<u32>(view._size.y);
    if (view._depth && view._depth.width() == w && view._depth.height() == h)
        return true;
    try {
        GpuTexture colour = view._samples > 1
                                ? _device->create_target(w, h, view._format, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
                                                         sample_count(view._samples))
                                : GpuTexture{};
        view._depth = _device->create_target(w, h, _depth_format, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET,
                                             sample_count(view._samples));
        view._colour = std::move(colour);
        return true;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: view targets not made", (LogFields{{.name = "reason", .value = e.what()}}));
        view._colour = {};
        view._depth = {};
        return false;
    }
}

bool GpuRenderer3D::make_targets(GpuView3D& view) {
    const SDL_GPUTextureFormat output = _owner->_target_format;
    const bool want_hdr = view._options.hdr || view._options.bloom > 0.0f;
    const bool hdr =
        want_hdr && SDL_GPUTextureSupportsFormat(_device->handle(), hdr_format, SDL_GPU_TEXTURETYPE_2D,
                                                 SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    const SDL_GPUTextureFormat format = hdr ? hdr_format : output;
    const u32 samples = view.upscaled() ? 1u : usable_samples(std::max(1u, view._options.samples), format);
    const u32 w = static_cast<u32>(view._size.x), h = static_cast<u32>(view._size.y);
    constexpr SDL_GPUTextureUsageFlags drawn = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    try {
        GpuTexture resolved =
            _device->create_target(static_cast<u32>(view.size().x), static_cast<u32>(view.size().y), output, drawn);
        GpuTexture scene = hdr ? _device->create_target(w, h, hdr_format, drawn) : GpuTexture{};
        GpuTexture pick, pick_depth;
        if (view._options.pick && _pick_shader &&
            SDL_GPUTextureSupportsFormat(_device->handle(), pick_format, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_COLOR_TARGET)) {
            pick = _device->create_target(static_cast<u32>(view.size().x), static_cast<u32>(view.size().y), pick_format,
                                          SDL_GPU_TEXTUREUSAGE_COLOR_TARGET);
            pick_depth = _device->create_target(static_cast<u32>(view.size().x), static_cast<u32>(view.size().y),
                                                _depth_format, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET);
        }
        GpuTexture filtered;
        if (view._post.filter)
            filtered = _post.linear_target(view._post.before_temporal ? view._size : view.size());
        GpuTexture bloom_a;
        if (hdr && view._options.bloom > 0.0f)
            bloom_a = _post.linear_target({std::max(1, view.size().x / 2), std::max(1, view.size().y / 2)});
        // Render targets' convention: premultiplied, sampled smoothly. SDL
        // frees the old targets once the GPU is done with them.
        view._resolved =
            std::make_shared<GpuTextureBackend>(std::move(resolved), /*premultiplied=*/true, ScaleMode::Linear);
        view._scene = std::move(scene);
        view._colour = {}; // (ensure_drawn_targets makes them for the first render that draws into them)
        view._depth = {};
        view._post.filtered = std::move(filtered);
        view._post._bloom_a = std::move(bloom_a);
        view._post._bloom_b = {}; // bound by the frame plan when stock bloom needs scratch
        view._pick = std::move(pick);
        view._pick_depth = std::move(pick_depth);
        view._pick_valid = false; // nothing has drawn into the new one yet
        release_taa(view);        // sized for the old targets
        view._hiz =
            {}; // Lod3D::occlusion's pyramid and depth are sized for them too, and the history of clusters is of no use
        view._hiz_levels = 0;
        view._occ_depth = {};
        view._occ_reset = true;
        view._samples = samples;
        view._hdr = hdr;
        view._format = format;
        view._output_format = output;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: view targets not made", (LogFields{{.name = "reason", .value = e.what()}}));
        return false;
    }
    // Made now rather than on the first draw: a cold driver cache takes tens of ms.
    for (const Pass pass : {Pass::Opaque, Pass::Alpha, Pass::Additive}) {
        pipeline(format, samples, true, pass);
        pipeline(format, samples, false, pass);
    }
    if (view._pick) {
        pipeline(pick_format, 1, true, Pass::Pick);
        pipeline(pick_format, 1, false, Pass::Pick);
    }
    if (hdr) {
        if (view._post._bloom_a && !view._post.custom_bloom)
            fullscreen(_post._bloom_shader.handle(), hdr_format);
        fullscreen(_post._output_shader.handle(), output);
        if (view._options.auto_exposure.enabled && _post._output_auto_shader)
            fullscreen(_post._output_auto_shader.handle(), output);
    }
    // Auto exposure's buffer now, not in the middle of a render (a new buffer's debug fill is an upload, which must
    // not land after the first metering).
    if (view._options.auto_exposure.enabled && _capabilities.auto_exposure && !view._post._exposure) {
        try {
            view._post._exposure = std::make_shared<GpuBuffer>(
                _device->create_buffer(exposure_buffer_usage, nullptr, exposure_state_bytes));
        } catch (const std::exception& e) {
            KIN_LOG_WARN_F("render", "3D: auto exposure buffer not made",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
        view._post._exposure_valid = false;
    }
    return true;
}

std::shared_ptr<IViewBackend3D> GpuRenderer3D::create_view(Vec2i size, const ViewOptions3D& options) {
    if (!std::isfinite(options.render_scale) || options.render_scale < .5f || options.render_scale > 1.f ||
        !std::isfinite(options.temporal_history_scale) || options.temporal_history_scale < 1.f ||
        options.temporal_history_scale > 2.f || (options.temporal_history_scale > 1.f && options.render_scale == 1.f) ||
        (options.render_scale < 1.f && !_capabilities.temporal_upscaling))
        return {};
    auto view = std::make_shared<GpuView3D>();
    view->_output_size = size;
    view->_size = options.render_scale == 1.f
                      ? size
                      : Vec2i{std::max(1, static_cast<i32>(std::ceil(size.x * options.render_scale))),
                              std::max(1, static_cast<i32>(std::ceil(size.y * options.render_scale)))};
    view->_options = options;
    if (!make_targets(*view)) {
        return {};
    }
    return view;
}

bool GpuRenderer3D::resize_view(IViewBackend3D& base, Vec2i size) {
    auto* view = dynamic_cast<GpuView3D*>(&base);
    if (!view) {
        return false;
    }
    const Vec2i old = view->_size;
    const Vec2i old_output = view->_output_size;
    view->_output_size = size;
    view->_size = view->_options.render_scale == 1.f
                      ? size
                      : Vec2i{std::max(1, static_cast<i32>(std::ceil(size.x * view->_options.render_scale))),
                              std::max(1, static_cast<i32>(std::ceil(size.y * view->_options.render_scale)))};
    if (!make_targets(*view)) {
        view->_size = old;
        view->_output_size = old_output;
        return false;
    }
    view->_extent = {};      // (the whole again)
    view->_ssr_seen = false; // (its pyramid's place moved with the size)
    return true;
}

// The passes that render a part of a view (its extent, from the top-left of its targets): the pre-pass, the ambient
// occlusion, the light grid, the main pass with its sky and fog, the screen-space reflections. The others read and
// write whole targets (the temporal resolve's history, the HDR output and bloom, GI's screen probes, the fog's sun
// shafts, the occlusion pyramid, picking, the contact shadows, the overlay's velocity).
bool GpuRenderer3D::renders_part(const IViewBackend3D& base, const Scene3D& scene, const IViewBackend3D* lit_by) const {
    const auto* view = dynamic_cast<const GpuView3D*>(&base);
    return view && renders_part(*view, scene, scene.global_illumination.enabled && (!lit_by || lit_by == &base));
}

bool GpuRenderer3D::renders_part(const GpuView3D& view, const Scene3D& scene, bool gi) {
    if (view._hdr || view._options.pick || view.upscaled())
        return false;
    const Scene3D* overlay = scene.overlay_if_any();
    // (A GI of its own builds windows round the view's whole picture; one borrowed is resolved over the part.)
    return !scene.taa.enabled && !scene.camera_effects.motion_blur.enabled && !gi &&
           !(scene.fog.enabled && scene.fog.sun_shadows) && !scene.lod.occlusion.enabled &&
           !scene.contact_shadows.enabled && !(overlay && !overlay->draws().empty());
}

bool GpuRenderer3D::render_lit_by(IViewBackend3D& base, const Scene3D& scene, const IViewBackend3D& lit_by,
                                  RenderDebugStats3D& stats) {
    const auto* source = dynamic_cast<const GpuView3D*>(&lit_by);
    const bool gi = scene.global_illumination.enabled && source != &base;
    const bool borrow = gi && source && source->_gi.lit && source->_gi.irradiance;
    const GiBorrow lent{*this, borrow ? source : nullptr, gi && !borrow};
    return render(base, scene, stats);
}

const char* GpuRenderer3D::set_view_effects(IViewBackend3D& base, const ViewEffects3D& effects) {
    auto* view = dynamic_cast<GpuView3D*>(&base);
    if (!view || !view->_resolved || !view->_resolved->texture().belongs_to(_device->handle()))
        return "view belongs to another device";
    if (!effects.bloom.empty() && (!_capabilities.custom_bloom || !view->_post._bloom_a))
        return "a bloom replacement needs a view with bloom enabled";
    if (!effects.filter.empty() && (!_capabilities.camera_filter || !view->_hdr))
        return "a camera filter requires an HDR view and sampled depth and normals";
    auto& state = view->_post;
    const auto* old_filter = state.filter.get();
    const auto old_params = state.filter_params;
    const bool old_before = state.before_temporal;
    if (const char* error = _post.configure(state, effects, effects.before_temporal ? view->_size : view->size()))
        return error;
    if ((old_before || state.before_temporal) &&
        (old_before != state.before_temporal || old_filter != state.filter.get() || old_params != state.filter_params))
        view->_taa_reset_asked = true;
    return nullptr;
}

const GpuTextureBackend* GpuRenderer3D::post_texture(const Texture& texture, bool attachment) const {
    const auto* gpu = dynamic_cast<const GpuTextureBackend*>(texture.backend().get());
    const auto usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | (attachment ? SDL_GPU_TEXTUREUSAGE_COLOR_TARGET : 0);
    return gpu && gpu->texture() && gpu->texture().belongs_to(_device->handle()) && !texture.array_layers() &&
                   gpu->texture().format() == hdr_format && (gpu->texture().usage() & usage) == usage
               ? gpu
               : nullptr;
}

bool GpuRenderer3D::render_bloom(const BloomTargets3D& targets, const Texture& source, const BloomOptions3D& options,
                                 RenderDebugStats3D& stats) {
    const auto* input = post_texture(source, false);
    const auto* result = post_texture(targets.result, true);
    const auto* scratch = post_texture(targets.scratch, true);
    if (!_capabilities.bloom_pass || !input || !result || !scratch || result->size() != scratch->size() ||
        source == targets.result || source == targets.scratch || targets.result == targets.scratch ||
        !std::isfinite(options.threshold) || options.threshold < 0)
        return false;
    const auto waits = _device->idle_waits();
    const auto pipelines = _owner->_pipelines.size();
    _owner->ensure_frame();
    _owner->flush_to_frame();
    for (const auto& t : {source, targets.result, targets.scratch})
        _owner->retain(t);
    input->mark_material_read(_owner->_frame_serial);
    // Both intermediates are read as well as written within the operation.
    result->mark_material_read(_owner->_frame_serial);
    scratch->mark_material_read(_owner->_frame_serial);
    const bool ok = _post.record_bloom(_owner->_frame->command_buffer(), input->texture(), result->texture(),
                                       scratch->texture(), options.threshold, stats);
    result->bump_version();
    scratch->bump_version(); // conservative after a recording failure/partial write too
    resume_2d();
    stats.pipelines_made = static_cast<u32>(_owner->_pipelines.size() - pipelines);
    stats.device_waits = static_cast<u32>(_device->idle_waits() - waits);
    return ok;
}

bool GpuRenderer3D::render_output(const RenderTarget& target, const Texture& source, const OutputOptions3D& options,
                                  RenderDebugStats3D& stats) {
    const auto* input = post_texture(source, false);
    const auto* bloom = options.bloom ? post_texture(options.bloom, false) : nullptr;
    const auto* output = dynamic_cast<const GpuTextureBackend*>(target.texture().backend().get());
    if (!_capabilities.output_pass || !input || !output || !output->texture() ||
        !output->texture().belongs_to(_device->handle()) || output->texture().format() != _owner->_target_format ||
        !(output->texture().usage() & SDL_GPU_TEXTUREUSAGE_COLOR_TARGET) || source == target.texture() ||
        (options.bloom && (!bloom || options.bloom == target.texture())) || !std::isfinite(options.exposure) ||
        options.exposure < 0 || !std::isfinite(options.bloom_strength) || options.bloom_strength < 0 ||
        (options.bloom_strength > 0 && !bloom))
        return false;
    const auto waits = _device->idle_waits();
    const auto pipelines = _owner->_pipelines.size();
    _owner->ensure_frame();
    _owner->flush_to_frame();
    _owner->retain(source);
    _owner->retain(target.texture());
    // A later CPU upload must not overtake this queued write, either.
    output->mark_material_read(_owner->_frame_serial);
    input->mark_material_read(_owner->_frame_serial);
    if (options.bloom_strength > 0) {
        _owner->retain(options.bloom);
        bloom->mark_material_read(_owner->_frame_serial);
    }
    const bool ok = _post.record_output(_owner->_frame->command_buffer(), input->texture(), output->texture(),
                                        options.bloom_strength > 0 ? &bloom->texture() : nullptr, options, stats);
    output->bump_version();
    resume_2d();
    stats.pipelines_made = static_cast<u32>(_owner->_pipelines.size() - pipelines);
    stats.device_waits = static_cast<u32>(_device->idle_waits() - waits);
    return ok;
}

namespace {
u64 texture_bytes(const GpuTexture& t) {
    return t ? static_cast<u64>(SDL_CalculateGPUTextureFormatSize(t.format(), t.width(), t.height(), 1)) : 0;
}
} // namespace

u64 GpuRenderer3D::feature_bytes(const GpuView3D& view) const {
    u64 bytes = 0;
    for (const auto& h : view._taa_gpu_particles)
        bytes += h->samples ? h->samples->size() : 0;
    for (const GpuTexture* t : {&view._ao_chain,
                                &view._ao_depth,
                                &view._ao_normals,
                                &view._ao_raw,
                                &view._ao_across,
                                &view._ao_upsampled,
                                &view._contact_raw,
                                &view._contact_across,
                                &view._fog_sun,
                                &view._taa_depth,
                                &view._taa_in,
                                &view._taa_sharp,
                                &view._taa_motion,
                                &view._taa_history[0],
                                &view._taa_history[1],
                                &view._taa_dilated[0],
                                &view._taa_dilated[1],
                                &view._taa_confidence[0],
                                &view._taa_confidence[1],
                                &view._blur_prepared,
                                &view._blur_result,
                                &view._blur_tiles[0],
                                &view._blur_tiles[1],
                                &view._dof_half,
                                &view._dof_half_blur,
                                &view._dof_blurred,
                                &view._dof_reach,
                                &view._dof_result,
                                &view._dof_tiles[0],
                                &view._dof_tiles[1],
                                &view._dof_focus[0],
                                &view._dof_focus[1],
                                &view._post._glow_flare,
                                &view._post._glow_streak,
                                &view._post._glow_final,
                                &view._sss_light,
                                &view._sss_scattered,
                                &view._occ_depth}) {
        bytes += texture_bytes(*t);
    }
    for (const GpuTexture& t : view._hiz) {
        bytes += texture_bytes(t);
    }
    for (const std::vector<GpuTexture>* chain : {&view._post._glow_down, &view._post._glow_up})
        for (const GpuTexture& t : *chain)
            bytes += texture_bytes(t);
    for (const GpuTexture* t :
         {&view._clouds_raw, &view._clouds_raw_distance, &view._clouds[0], &view._clouds[1], &view._clouds_distance[0],
          &view._clouds_distance[1], &view._cloud_shadow, &view._cloud_screen}) {
        bytes += texture_bytes(*t);
    }
    // The fog's volumes (Fog3D::volumetric): three of four halves a cell.
    if (view._fog_volume_sum) {
        bytes += 3ull * 8ull * view._fog_volume_cells[0] * view._fog_volume_cells[1] * view._fog_volume_cells[2];
    }
    for (const std::shared_ptr<GpuBuffer>& h : view._occ_history) {
        bytes += h ? h->size() : 0u;
    }
    for (const std::shared_ptr<GpuBuffer>& b :
         {_gcb[1].scan, _gcb[1].blocks, _gcb[1].args, _gcb[1].list, _gcb[1].counts, _gcb[1].indices, _gc_job_history}) {
        bytes += b ? b->size() : 0u;
    }
    // The GI scene, every level's: a half, two 8-bit texels and four halves a voxel, and the build's two words (in
    // owners and seeds), plus the byte of subcell coverage; the lit scene's four halves on each side; the probes'
    // atlases (8 x 8 of four halves, 16 x 16 of two, four halves of data a probe), their rays and lists; their light on
    // the view (four halves a texel, twice).
    const GpuView3D::Gi& gi = view._gi;
    const u64 voxels = static_cast<u64>(gi.size[0]) * gi.size[1] * gi.size[2] * gi.levels;
    bytes += gi.distance ? voxels * (2 + 4 + 4 + 8) : 0u;
    bytes += gi.subcells ? voxels : 0u;
    bytes += gi.radiance ? voxels * 16 : 0u;
    bytes += gi.irradiance ? static_cast<u64>(gi.probe_counts[0]) * gi.probe_counts[1] * gi.probe_counts[2] *
                                 gi.probe_levels * (64 * 8 + 256 * 4 + 8)
                           : 0u;
    bytes += gi.light ? static_cast<u64>(gi.light.width()) * gi.light.height() * 16 : 0u;
    bytes += gi.last_light ? static_cast<u64>(gi.last_light.width()) * gi.last_light.height() * 16 : 0u;
    bytes += gi.coverage ? static_cast<u64>(gi.coverage.width()) * gi.coverage.height() * 2 : 0u;
    bytes += gi.raw_coverage ? static_cast<u64>(gi.raw_coverage.width()) * gi.raw_coverage.height() * 4 : 0u;
    bytes += gi.surface_light ? static_cast<u64>(gi.surface_light.width()) * gi.surface_light.height() * 16 : 0u;
    for (const std::shared_ptr<GpuBuffer>& b :
         {gi.owners, gi.seeds, gi.rays, gi.place_list, gi.batch_list, gi.light_list}) {
        bytes += b ? b->size() : 0u;
    }
    // The area lights': each voxel's light from them, their light on the view and the render before's, and their
    // hierarchies, emitters and lists.
    bytes += gi.area_cache ? voxels * 8 : 0u;
    for (const GpuTexture* t : {&gi.area, &gi.area_before}) {
        bytes += *t ? static_cast<u64>(t->width()) * t->height() * 8 : 0u;
    }
    for (const std::shared_ptr<GpuBuffer>& b :
         {gi.area_triangles, gi.area_nodes, gi.area_emitters, gi.area_explicit, gi.area_scene, gi.area_shading,
          gi.area_retry_args, gi.area_retry_list}) {
        bytes += b ? b->size() : 0u;
    }
    return bytes;
}

bool GpuRenderer3D::render_surface(const SurfaceTargets3D& targets, IPreparedSceneBackend3D& input,
                                   const SurfaceOptions3D& options, RenderDebugStats3D& stats) {
    auto* prepared = dynamic_cast<GpuPreparedScene3D*>(&input);
    const auto& colour_texture = targets.linear_colour ? targets.linear_colour : targets.colour.texture();
    const auto* colour = dynamic_cast<const GpuTextureBackend*>(colour_texture.backend().get());
    const auto* depth = dynamic_cast<const GpuTextureBackend*>(targets.depth.backend().get());
    const auto valid = [&](const GpuTextureBackend* t, SDL_GPUTextureFormat format, SDL_GPUTextureUsageFlags usage) {
        return t && t->texture() && t->texture().belongs_to(_device->handle()) && t->texture().format() == format &&
               (t->texture().usage() & usage) == usage;
    };
    if (!_capabilities.surface_pass || !prepared || prepared->owner != this || !prepared->valid() ||
        bool(targets.colour) == bool(targets.linear_colour) || targets.depth.array_layers() ||
        colour_texture.array_layers() ||
        !valid(colour, targets.linear_colour ? hdr_format : _owner->_target_format,
               SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER) ||
        !valid(depth, SDL_GPU_TEXTUREFORMAT_D32_FLOAT,
               SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER) ||
        colour->size() != depth->size())
        return false;
    const auto& scene = *prepared->sources[0].scene;
    const std::array material_outputs{colour_texture, targets.depth};
    if (!validate_material_inputs(scene, material_outputs))
        return false;
    if (!_lights_available && !scene.lights.spots.empty())
        return false;
    if (const auto* env = dynamic_cast<const GpuEnvironment3D*>(scene.lights.environment.backend().get());
        scene.lights.environment && (!env || !env->source.belongs_to(_device->handle())))
        return false;
    // Reject attachment feedback before recording, including overlay/custom materials.
    for (const auto& source : prepared->sources)
        if (source.scene)
            for (const auto& draw : source.scene->draws())
                for (const auto* t :
                     {&draw.material.texture, &draw.material.metallic_roughness, &draw.material.normal,
                      &draw.material.occlusion, &draw.material.emissive_texture, &draw.material.graph_maps})
                    if (*t && (*t == colour_texture || *t == targets.depth))
                        return false;
    const auto* shadow = options.sun_shadow;
    const GpuTextureBackend* shadow_depth = nullptr;
    if (shadow) {
        if (shadow->projection.count > max_shadow_cascades)
            return false;
        if (shadow->projection.count) {
            shadow_depth = dynamic_cast<const GpuTextureBackend*>(shadow->depth.backend().get());
            if (!valid(shadow_depth, SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTUREUSAGE_SAMPLER) ||
                shadow->depth.array_layers() < shadow->projection.count ||
                shadow->depth.array_layers() > max_shadow_cascades || shadow->depth.size().x != shadow->depth.size().y)
                return false;
        }
        for (u32 k = 0; k < shadow->projection.count; ++k) {
            const auto& c = shadow->projection.cascade[k];
            for (const auto value : c.view_projection.m)
                if (!std::isfinite(value))
                    return false;
            if (!std::isfinite(c.texel_world) || c.texel_world <= 0 || !std::isfinite(c.depth_range) ||
                c.depth_range <= 0 || !std::isfinite(c.slice_near) || !std::isfinite(c.slice_far) ||
                !std::isfinite(c.blend_from))
                return false;
            if (shadow->projection.count > 1 &&
                (c.slice_near < 0 || c.slice_far <= c.slice_near || c.blend_from < c.slice_near ||
                 c.blend_from > c.slice_far || (k && c.slice_far <= shadow->projection.cascade[k - 1].slice_far)))
                return false;
        }
    }
    const auto* local = options.local_shadows;
    const GpuTextureBackend* local_depth = nullptr;
    if (local && !local->maps.empty()) {
        local_depth = dynamic_cast<const GpuTextureBackend*>(local->depth.backend().get());
        if (!_capabilities.local_shadow_pass ||
            !valid(local_depth, SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTUREUSAGE_SAMPLER) ||
            !valid_local_maps(*local, scene))
            return false;
    }
    const auto* colour_input =
        options.colour_input ? dynamic_cast<const GpuTextureBackend*>(options.colour_input.backend().get()) : nullptr;
    if (options.colour_input && (options.stage != SurfaceStage3D::Transparent ||
                                 options.colour_input == colour_texture || options.colour_input.array_layers() ||
                                 !valid(colour_input, colour->texture().format(), SDL_GPU_TEXTUREUSAGE_SAMPLER) ||
                                 colour_input->size() != colour->size()))
        return false;
    const auto* soft_depth =
        options.soft_depth ? dynamic_cast<const GpuTextureBackend*>(options.soft_depth.backend().get()) : nullptr;
    if (options.soft_depth &&
        (!options.particles || options.soft_depth == targets.depth || options.soft_depth.array_layers() ||
         !valid(soft_depth, SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTUREUSAGE_SAMPLER) ||
         soft_depth->size() != colour->size()))
        return false;
    if (options.particles) {
        if (!_capabilities.surface_particles || options.stage == SurfaceStage3D::Opaque ||
            (scene_has_soft_particles(scene) && (!soft_depth || !_capabilities.surface_soft_particles)))
            return false;
        const auto particle_texture = [&](const ParticleLook3D& look) {
            if (!look.texture)
                return true;
            const auto* image = dynamic_cast<const GpuTextureBackend*>(look.texture.backend().get());
            return image && image->texture() && image->texture().belongs_to(_device->handle()) &&
                   (image->texture().usage() & SDL_GPU_TEXTUREUSAGE_SAMPLER) && !look.texture.array_layers() &&
                   (look.texture.format() == TextureFormat::Rgba8 ||
                    texture_format_compressed(look.texture.format())) &&
                   look.texture != colour_texture && look.texture != targets.depth;
        };
        for (const auto& system : scene.gpu_particle_draws())
            if (!particle_texture(system.backend()->description().look))
                return false;
        for (const auto& draw : scene.particle_draws())
            if (!particle_texture(draw.look))
                return false;
        for (const auto* layer : {&scene.weather.rain, &scene.weather.snow, &scene.weather.dust, &scene.weather.mist})
            if (layer->intensity > 0 && !particle_texture(layer->look))
                return false;
    }
    const auto waits = _device->idle_waits();
    const auto pipelines = _owner->_pipelines.size();
    collect_mesh_buffers();
    if (!preparation_live(prepared->frame))
        return false;
    GpuView3D scratch;
    scratch._size = colour->size();
    scratch._options.background = options.background;
    scratch._format = scratch._output_format = colour->texture().format();
    scratch._resolved = std::static_pointer_cast<GpuTextureBackend>(colour_texture.backend());
    FrameCtx ctx{&scratch, scene, stats};
    ctx.prepared = prepared;
    ctx.surface_only = true;
    ctx.surface_stage = options.stage;
    ctx.particle_depth = soft_depth ? &soft_depth->texture() : nullptr;
    ctx.surface_depth = &depth->texture();
    _particle_batches.clear();
    setup_frame(ctx);
    choose_point_lights(ctx);
    choose_local_lights(ctx);
    ctx.lights_variant = ctx.lights_variant || ctx.baked; // (the bake is read by the light variants only)
    if (local_depth) {
        ctx.local_depth = &local_depth->texture();
        ctx.lu.local[0] = 1.f / static_cast<f32>(local->depth.size().x);
        ctx.lights_variant = true;
        // The maps in the block's order (a spot's by the spots' count, a cube's six by the cubes'), each its own layer
        // of the given array, whole. A cube's faces are derived from its light in the shader; one whose projections
        // are not those (the caller's own) has its six matrices in the spots' slots left over, and where they are
        // too few the surface is not drawn.
        u32 spot_maps = 0, cubes = 0;
        for (const auto& map : local->maps) {
            spot_maps += map.source.kind == LocalShadowKind3D::Spot ? 1u : 0u;
        }
        u32 free_matrix = spot_maps;
        spot_maps = 0;
        for (const auto& map : local->maps) {
            const bool spot = map.source.kind == LocalShadowKind3D::Spot;
            const u32 first = spot ? spot_maps++ : max_spot_shadow_maps + cube_faces * cubes++;
            const Vec3f position =
                spot ? scene.lights.spots[map.source.light].position : scene.lights.points[map.source.light].position;
            for (u32 face = 0; face < (spot ? 1u : cube_faces); ++face) {
                put_local_map(ctx.lu, first + face, map.projection[face], map.source.resolution,
                              static_cast<f32>(local->depth.size().x), position, map.bias, map.normal_offset,
                              map.softness, map.fade_distance, map.source.first_layer + face, 0, 0);
            }
            if (!spot && !standard_cube(map.projection, position)) {
                if (free_matrix + cube_faces > max_spot_shadow_maps) {
                    return false;
                }
                for (u32 face = 0; face < cube_faces; ++face) {
                    std::memcpy(ctx.lu.local_matrix + 16 * (free_matrix + face), map.projection[face].view_projection.m,
                                16 * sizeof(f32));
                }
                put(ctx.lu.local_p + 4 * (cubes - 1), {static_cast<f32>(free_matrix), 0.0f, 0.0f}, -1.0f);
                free_matrix += cube_faces;
            }
            if (spot) {
                for (u32 k = 0; k < ctx.spots.size(); ++k)
                    if (ctx.spots[k] == map.source.light) {
                        ctx.spot_layers[k] = static_cast<f32>(first);
                        if (k < max_spot_lights)
                            ctx.lu.spots[16 * k + 13] = ctx.spot_layers[k];
                    }
            } else {
                for (u32 k = 0; k < ctx.chosen.size(); ++k)
                    if (ctx.chosen[k].second == &scene.lights.points[map.source.light]) {
                        ctx.point_layers[k] = static_cast<f32>(first);
                        if (k < max_lights)
                            ctx.lu.point_shadow[4 * k] = ctx.point_layers[k];
                    }
            }
            stats.local_shadow_maps += spot ? 1 : cube_faces;
        }
    }
    build_light_grid(ctx);
    cull_and_upload(ctx);
    if (options.particles)
        prepare_particles(ctx);
    order_draws(ctx);
    begin_commands(ctx);
    probe_copies_pass(ctx);
    _owner->retain(colour_texture);
    _owner->retain(targets.depth);
    colour->mark_material_read(_owner->_frame_serial);
    depth->mark_material_read(_owner->_frame_serial);
    if (local_depth)
        _owner->retain(local->depth);
    if (soft_depth) {
        _owner->retain(options.soft_depth);
        soft_depth->mark_material_read(_owner->_frame_serial);
    }
    if (colour_input) {
        _owner->retain(options.colour_input);
        colour_input->mark_material_read(_owner->_frame_serial);
    }
    // The surface culls only its camera. Shadow membership was already recorded
    // by its producer; injecting the supplied projection must not add GPU views.
    cluster_pass_gpu(ctx, 0);
    if (shadow_depth) {
        _owner->retain(shadow->depth);
        ctx.sun_depth = &shadow_depth->texture();
        ctx.sun_size = static_cast<u32>(shadow->depth.size().x);
        ctx.sun_layers = shadow->depth.array_layers();
        ctx.cascades = shadow->projection.count;
        ctx.plan = shadow->projection;
        ctx.light_vp = ctx.plan.cascade[0].view_projection;
        ctx.texel_world = ctx.plan.cascade[0].texel_world;
        ctx.depth_range = ctx.plan.cascade[0].depth_range;
        ctx.shadows = ctx.sun_shines && scene.lights.sun_shadow_strength > 0;
    }
    stats.lights_variant = ctx.lights_variant;
    bool complete = true;
    if (colour_input) {
        if (auto* copy = SDL_BeginGPUCopyPass(ctx.commands)) {
            const SDL_GPUTextureLocation from{.texture = colour_input->texture().handle()};
            const SDL_GPUTextureLocation to{.texture = colour->texture().handle()};
            SDL_CopyGPUTextureToTexture(copy, &from, &to, colour->texture().width(), colour->texture().height(), 1,
                                        true);
            SDL_EndGPUCopyPass(copy);
            ++stats.surface_colour_copies;
        } else
            complete = false;
    }
    if (complete)
        complete = main_pass(ctx);
    colour->bump_version(); // conservatively publish partial recording too
    if (options.stage != SurfaceStage3D::Transparent)
        depth->bump_version();
    resume_2d();
    stats.pipelines_made = static_cast<u32>(_owner->_pipelines.size() - pipelines);
    stats.device_waits = static_cast<u32>(_device->idle_waits() - waits);
    return complete;
}

void GpuRenderer3D::age_targets(FrameCtx& ctx) {
    GpuView3D& v = *ctx.view;
    RenderDebugStats3D& stats = ctx.stats;
    // Used this render: the group's idle count restarts. Idle: it counts up and, on reaching the limit, gives the group
    // back.
    const auto age = [&](u32& idle, bool used, bool held, const std::function<void()>& release) {
        if (used) {
            idle = 0;
        } else if (held && ++idle >= _release_after) {
            release();
            idle = 0;
            ++stats.targets_released;
        } else if (!held) {
            idle = 0;
        }
    };
    age(v._idle_drawn, !ctx.taa, v._colour || v._depth, [&] {
        v._colour = {};
        v._depth = {};
    });
    age(v._idle_ao, ctx.occluded, v._ao_raw || v._ao_across || v._ao_upsampled, [&] {
        v._ao_raw = {};
        v._ao_across = {};
        v._ao_upsampled = {};
        v._ao_upsampled_ready = false;
    });
    age(v._idle_contact, ctx.contacted, v._contact_raw || v._contact_across, [&] {
        v._contact_raw = {};
        v._contact_across = {};
    });
    age(v._idle_depth, ctx.prepass_ran, static_cast<bool>(v._ao_depth), [&] {
        v._ao_depth = {};
        v._ao_chain = {};
    });
    // The normals are also the main pass's velocity, and the TAA's last velocity swaps with them while it runs.
    age(v._idle_normals, ctx.prepass_ran || ctx.main_velocity, static_cast<bool>(v._ao_normals),
        [&] { v._ao_normals = {}; });
    age(v._idle_taa, ctx.taa,
        v._taa_depth || v._taa_history[0] || v._taa_history[1] || v._taa_in || v._taa_sharp || v._taa_motion,
        [&] { release_taa(v); });
    age(v._idle_occlusion, ctx.occlusion, v._hiz_levels > 0 || v._occ_depth || v._occ_history[0] || v._occ_history[1],
        [&] {
            v._hiz = {};
            v._hiz_levels = 0;
            v._occ_depth = {};
            v._occ_history = {};
            v._occ_layout.clear();
            v._occ_words = 0;
            v._occ_reset = true;
        });
    age(v._idle_gi, ctx.gi, static_cast<bool>(v._gi.distance), [&] { release_gi(v); });
    age(v._idle_sss, ctx.sss_wanted, v._sss_light || v._sss_scattered, [&] {
        v._sss_light = {};
        v._sss_scattered = {};
    });
    age(v._idle_glow, v._post._glow_used, !v._post._glow_down.empty() || static_cast<bool>(v._post._glow_final), [&] {
        v._post._glow_down.clear();
        v._post._glow_up.clear();
        v._post._glow_flare = {};
        v._post._glow_streak = {};
        v._post._glow_final = {};
    });
    v._post._glow_used = false;
    age(v._idle_dof, ctx.focused, v._dof_half || v._dof_result || v._dof_focus[0], [&] {
        v._dof_half = {};
        v._dof_half_blur = {};
        v._dof_blurred = {};
        v._dof_reach = {};
        v._dof_result = {};
        v._dof_tiles = {};
        v._dof_focus = {};
        v._dof_focus_valid = false;
        v._dof_time_seen = false;
    });
    age(v._idle_blur, ctx.blurred, v._blur_prepared || v._blur_result || v._blur_tiles[0], [&] {
        v._blur_prepared = {};
        v._blur_result = {};
        v._blur_tiles = {};
        v._blur_time_seen = false;
    });
    // The renderer's second gathered buffer (occlusion culling's 12 bytes a triangle of the room) goes when no view has
    // used it.
    const bool second_held = _gcb[1].indices || _gcb[1].scan || _gc_job_history;
    if (ctx.occlusion) {
        _idle_occlusion_renders = 0;
    } else if (second_held && ++_idle_occlusion_renders >= _release_after) {
        _gcb[1] = {};
        _gc_job_history = {};
        _idle_occlusion_renders = 0;
        ++stats.targets_released;
    }
    stats.feature_bytes = feature_bytes(v);
}

void GpuRenderer3D::ensure_buffer(std::shared_ptr<GpuBuffer>& buffer, u32 bytes, u32 minimum,
                                  SDL_GPUBufferUsageFlags usage) {
    if (!buffer || buffer->size() < bytes) {
        const u32 size = std::max({bytes, buffer ? buffer->size() * 2 : 0u, minimum});
        buffer = std::make_shared<GpuBuffer>(_device->create_buffer(usage, nullptr, size));
    }
}

void GpuRenderer3D::resume_2d() {
    _owner->_batch.begin(_owner->current_target(), _owner->_clear_color, /*do_clear=*/false);
}

void GpuRenderer3D::setup_frame(FrameCtx& ctx) {
    _cutout_time = ctx.scene.time;
    // (The time of the view's frame before, for a moving surface's previous position: its first frame has none.)
    if (!ctx.view->_offset_clock_seen) {
        ctx.view->_offset_clock[0] = ctx.view->_offset_clock[1] = ctx.scene.time;
        ctx.view->_offset_clock_seen = true;
    } else if (ctx.scene.time != ctx.view->_offset_clock[0]) {
        ctx.view->_offset_clock[1] = ctx.view->_offset_clock[0];
        ctx.view->_offset_clock[0] = ctx.scene.time;
    }
    _offset_time[0] = ctx.view->_offset_clock[0];
    _offset_time[1] = ctx.view->_offset_clock[1];
    _offset_eye = ctx.scene.camera.position;
    _offset_forward = ctx.scene.camera.forward();
    GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    RenderDebugStats3D& stats = ctx.stats;
    const Vec2i camera_size = view->upscaled() ? view->size() : view->extent();
    ctx.aspect = static_cast<f32>(camera_size.x) / static_cast<f32>(camera_size.y);
    const Scene3D* overlay = scene.overlay_if_any();
    ctx.scenes = {&scene, !ctx.geometry_only && overlay && !overlay->draws().empty() ? overlay : nullptr};
    for (u32 s = 0; s < 2; ++s) {
        if (ctx.scenes[s]) {
            ctx.view_projections[s] = ctx.scenes[s]->camera.view_projection(ctx.aspect);
            ctx.frustums[s] = ctx.whole_frustums[s] = frustum_of(ctx.view_projections[s]);
            const Camera3D& camera = ctx.scenes[s]->camera;
            if (const f32 n = length(camera.clip_plane.xyz()); camera.clipped() && n > 0 && std::isfinite(n))
                ctx.frustums[s].planes[ctx.frustums[s].count++] = {camera.clip_plane.x / n, camera.clip_plane.y / n,
                                                                   camera.clip_plane.z / n, camera.clip_plane.w / n};
        }
    }
    // Every pass of this render, the overlay's too, reads mipmapped textures with the scene's anisotropy and mip bias.
    _anisotropy = std::clamp(scene.anisotropy, 1u, _capabilities.max_anisotropy);
    _lod_bias = _capabilities.texture_lod_bias && std::isfinite(scene.texture_lod_bias)
                    ? static_cast<i32>(
                          std::lround(std::clamp(scene.texture_lod_bias +
                                                     (view->upscaled() ? std::log2(view->_options.render_scale) : 0.0f),
                                                 -2.0f, 2.0f) *
                                      16.0f))
                    : 0;

    // Baked lighting where it can be drawn: Baked lights are then not drawn (their light is in the bake).
    ctx.baked = ctx.geometry_only ? nullptr : baked_lighting(scene);
    const bool sun_drawn = !(ctx.baked && scene.lights.sun.bake == LightBake3D::Baked);
    if (ctx.geometry_only || ctx.surface_only) {
        ctx.sun_shines =
            sun_drawn && scene.lights.sun.color.r + scene.lights.sun.color.g + scene.lights.sun.color.b > 0;
        _gpu_markers = scene.debug.gpu_pass_markers;
        ctx.drawn = ctx.view_projections;
        ctx.main_projection = scene.camera.projection_matrix(ctx.aspect);
        stats.samples = 1;
        return;
    }

    choose_temporal(ctx);
    // A sun with no colour lights nothing and casts nothing: no shadow map, no contact shadows.
    ctx.sun_shines = sun_drawn && scene.lights.sun.color.r + scene.lights.sun.color.g + scene.lights.sun.color.b > 0.0f;
    // Contact shadows are the sun's shadow: they fade with sun_shadow_strength (in the shader, through the lights
    // variant), and at 0 there is nothing to march for.
    ctx.contact_wanted = scene.contact_shadows.enabled && ctx.sun_shines && scene.lights.sun_shadow_strength > 0.0f;
    // The velocity comes from the main pass when nothing else needs a pre-pass (prepass() decides, as it knows the
    // frame's draws); the pre-pass's targets are made here only for what does.
    _gpu_markers = scene.debug.gpu_pass_markers;
    // Soft particles read the pre-pass's depth: it is made for them where nothing else needs it (and the velocity then
    // comes from it).
    ctx.soft_particles = _soft_particles_available && _ao_available && scene_has_soft_particles(scene);
    // Global illumination's probes are read on what the pre-pass drew (gi_resolve).
    const bool gi_wanted =
        scene.global_illumination.enabled && scene.global_illumination.probes.enabled && _gi_available && !_gi_off;
    // The fog's sunlit share (Fog3D::sun_shadows) is walked on what the pre-pass drew.
    const Fog3D& asked_fog = scene.fog;
    // (Added to a float picture: without one, the pre-pass they need is not drawn for them.)
    const bool float_picture = ctx.taa || view->_hdr;
    ctx.fog_sun_wanted = float_picture && _fog_sun_pipeline && _fog_available && asked_fog.enabled &&
                         asked_fog.sun_shadows && asked_fog.sun_scatter > 0.0f && asked_fog.max_opacity > 0.0f &&
                         (asked_fog.density > 0.0f || asked_fog.height_density > 0.0f) &&
                         scene.camera.projection == Projection3D::Perspective &&
                         scene.lights.sun_shadow_strength > 0.0f && scene.lights.shadow_area.size().x > 0.0f;
    // The lights' light in the fog (Fog3D::volumetric) is added at the depth the pre-pass drew.
    ctx.fog_volume_wanted =
        float_picture && _fog_volume_pipeline && _fog_available && fog_volume_possible(asked_fog, scene.camera);
    // The clouds' shadow, of a sun over the horizon: on the surfaces the pre-pass draws (which it needs).
    ctx.cloud_shadow_wanted = !ctx.surface_only && _cloud_shadow_pipeline && _clouds_trace_pipeline &&
                              clouds_possible(scene.clouds, scene.camera) && scene.clouds.shadows &&
                              scene.clouds.shadow_strength > 0.0f && scene.lights.sun.direction.y > 0.0f &&
                              scene.lights.sun.color.r + scene.lights.sun.color.g + scene.lights.sun.color.b > 0.0f;
    // A volume that holds the sun's in-scattering, through its shadow, does the walk's work.
    if (ctx.fog_volume_wanted && asked_fog.volumetric.sun_and_moon) {
        ctx.fog_sun_wanted = false;
    }
    if (!ctx.fog_sun_wanted && view->_fog_sun) {
        view->_fog_sun = {};
    }
    if (!ctx.fog_volume_wanted && view->_fog_volume_sum) {
        view->_fog_volume = {};
        view->_fog_volume_sum = {};
        view->_fog_volume_reach = {};
        view->_fog_volume_valid = false;
        view->_fog_volume_cells = {};
    }
    // Screen-space reflections trace through what the pre-pass drew, for the light variants (as the probes').
    ctx.ssr_wanted = scene.ssr.enabled && _ssr_pipeline && _ssr_dummy && _ao_available && _lights_available &&
                     scene.camera.projection == Projection3D::Perspective;
    if (!ctx.ssr_wanted && view->_ssr_buffer) {
        view->_ssr_buffer.reset();
        view->_ssr_seen = false;
    }
    // Subsurface scattering: its materials' profiles (distinct radii, 16 at most), and whether it runs: a float picture
    // (HDR or TAA), the pre-pass's depth in the main pass's format (the subsurface pass draws over it).
    // (Found once for each of a few scenes at their draws' revision: not every draw's material read every render.)
    ctx.sss_profile_count = 0;
    if (_capabilities.subsurface && (ctx.taa || view->_hdr) && _ao_depth_format == _depth_format) {
        auto found = std::ranges::find_if(_sss_scans, [&](const SubsurfaceScan& scan) {
            return scan.identity == scene.draw_identity() && scan.revision == scene.draw_revision();
        });
        if (found == _sss_scans.end()) {
            found = _sss_scans.begin() + (_sss_scan_next++ % _sss_scans.size());
            *found = {scene.draw_identity(), scene.draw_revision()};
            for (const Scene3D::Draw& draw : scene.draws())
                if (subsurface_material(draw.material))
                    (void)subsurface_profile(found->profiles, found->count, draw.material.subsurface_radius);
        }
        ctx.sss_profiles = found->profiles;
        ctx.sss_profile_count = found->count;
    }
    ctx.sss_wanted = ctx.sss_profile_count > 0;
    stats.subsurface_profiles = ctx.sss_profile_count;
    const bool needs_prepass = view->_post.filter || scene.ambient_occlusion.enabled || ctx.contact_wanted ||
                               scene.lod.occlusion.enabled || ctx.soft_particles || gi_wanted || ctx.fog_sun_wanted ||
                               ctx.fog_volume_wanted || ctx.ssr_wanted || ctx.sss_wanted;
    setup_temporal(ctx, needs_prepass);
    // The sky and the fog, where the device made their shaders.
    ctx.sky = scene.sky.enabled;
    if (ctx.sky && !_sky_available) {
        warn_once(_sky_warned, "3D: the sky asked for, but this device's shaders for it were not made: off");
        ctx.sky = false;
    }
    const Fog3D& fog = scene.fog;
    ctx.fog = fog.enabled && (fog.density > 0.0f || fog.height_density > 0.0f) && fog.max_opacity > 0.0f;
    if (ctx.fog && !_fog_available) {
        warn_once(_fog_warned, "3D: fog asked for, but this device's shaders for it were not made: off");
        ctx.fog = false;
    }
    fog_under_clouds(ctx);
}

void GpuRenderer3D::begin_commands(FrameCtx& ctx) {
    RenderDebugStats3D& stats = ctx.stats;
    ctx.environment = dynamic_cast<GpuEnvironment3D*>(ctx.scene.lights.environment.backend().get());
    if (ctx.environment && (!_filter_pipeline || !ctx.environment->specular)) {
        ctx.environment = nullptr;
    }

    // The 2D draws so far first; the passes record between them and the next.
    _owner->ensure_frame();
    _owner->flush_to_frame();
    ctx.commands = _owner->_frame->command_buffer();
    ctx.storage = _instances ? _instances->handle() : nullptr;
    ctx.joints = _joints ? _joints->handle() : nullptr;
    ctx.joint_offsets = _joint_offsets ? _joint_offsets->handle() : nullptr;
    SDL_GPUCommandBuffer* commands = ctx.commands;

    // Lights3D::sky_lights_scene: the environment is the sky's, made again when the sky has moved.
    if (!ctx.surface_only)
        sky_environment(ctx);
    ctx.sky_pass = ctx.sky && (ctx.scene.sky.mode == SkyMode3D::Procedural || ctx.environment != nullptr);

    // An environment used for the first time: its filtered copies, once.
    if (ctx.environment && !ctx.environment->filtered) {
        filter_environment(commands, *ctx.environment);
        ++stats.environment_prefilters;
    }
    prepare_reflections(ctx);

    // Without shadows the shader still samples a map: one that is all far.
    if ((!ctx.shadows || ctx.lights_variant) && _no_shadow && !_no_shadow_cleared) {
        const SDL_GPUDepthStencilTargetInfo clear = depth_target(_no_shadow.handle(), SDL_GPU_STOREOP_STORE);
        if (SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(commands, nullptr, 0, &clear)) {
            SDL_EndGPURenderPass(pass);
            _no_shadow_cleared = true;
        }
    }
}

detail::FrameConfig3D GpuRenderer3D::frame_config(const GpuView3D& view, const Scene3D& scene,
                                                  detail::FrameConfig3D config) const {
    config.size = view.size();
    config.shading = view._size;
    config.linear = view._hdr || config.velocity;
    config.bloom = bool(view._post._bloom_a);
    config.exposure = view._hdr && view._options.auto_exposure.enabled && view._output_format != hdr_format &&
                      _capabilities.auto_exposure;
    config.custom_bloom = bool(view._post.custom_bloom);
    config.filter = bool(view._post.filter);
    config.before_temporal = view._post.before_temporal;
    config.borrowed_gi = _gi_borrowed != nullptr;
    config.shadow_cache = scene.lights.cache_shadows;
    config.clouds = _clouds_trace_pipeline && _clouds_apply_shader && clouds_possible(scene.clouds, scene.camera);
    config.geometry = _ao_available && (config.geometry || config.filter || config.gi || config.borrowed_gi ||
                                        config.ssr || config.fog_volume);
    config.depth =
        _ao_depth_format == SDL_GPU_TEXTUREFORMAT_D32_FLOAT ? TextureFormat::Depth32Float : TextureFormat::Depth24Unorm;
    return config;
}

bool GpuRenderer3D::prepare_frame_plan(GpuView3D& view, const detail::FrameConfig3D& config, bool reference) {
    if (!view._frame_plan.prepare(config, reference)) {
        _refusal = "could not compile the 3D frame graph";
        return false;
    }
    if (view._hdr && view._options.auto_exposure.enabled && view._output_format != hdr_format &&
        !_capabilities.auto_exposure)
        warn_once(_post._auto_exposure_warned, "3D: auto exposure asked for, but this device cannot do it: off");
    const auto& frame = view._frame_plan.current();
    auto& scratch = view._post._bloom_b;
    if (frame.bloom_scratch_slot == graph_no_slot) {
        if (scratch)
            scratch = {};
        return true;
    }
    const auto size = frame.graph->slots[frame.bloom_scratch_slot].size;
    if (!scratch || scratch.width() != static_cast<u32>(size.x) || scratch.height() != static_cast<u32>(size.y)) {
        try {
            scratch = _post.linear_target(size);
        } catch (const std::exception&) {
            _refusal = "could not allocate the stock bloom scratch target";
            return false;
        }
    }
    return true;
}

bool GpuRenderer3D::render(IViewBackend3D& base, const Scene3D& scene, RenderDebugStats3D& stats) {
    return render_scene(base, scene, stats, nullptr);
}
bool GpuRenderer3D::render_scene(IViewBackend3D& base, const Scene3D& scene, RenderDebugStats3D& stats,
                                 GpuPreparedScene3D* prepared) {
    struct CountWaits { // on every way out
        RenderDebugStats3D& stats;
        const GpuDevice& device;
        u64 before = device.idle_waits();
        ~CountWaits() { stats.device_waits = static_cast<u32>(device.idle_waits() - before); }
    } count_waits{stats, *_device};
    collect_mesh_buffers();
    auto* view = dynamic_cast<GpuView3D*>(&base);
    if (!view || !view->_resolved || !view->_resolved->texture().belongs_to(_device->handle()) || !_vertex_shader ||
        !_fragment_shader) {
        return false;
    }
    // Only a completed render that resolved GI can supply the next render's lighting history. This also covers
    // failed geometry/main passes and successful renders with GI disabled, before TAA advances its own history.
    struct GiHistoryFrame {
        GpuView3D::Gi& gi;
        bool resolved = false;
        ~GiHistoryFrame() {
            if (!resolved)
                gi.has_last = false;
        }
    } gi_history{view->_gi};
    // The 2D pipeline's colour format changed (set_color_space): the view follows.
    if (view->_output_format != _owner->_target_format && !make_targets(*view)) {
        return false;
    }
    // A part asked for (set_render_size) of a scene whose passes need whole targets: the whole, then.
    if (view->extent() != view->_size &&
        !renders_part(*view, scene, scene.global_illumination.enabled && !_gi_borrowed && !_gi_off)) {
        warn_once(_part_warned, "3D: part of a view asked for (View3D::set_render_size) with a scene that cannot "
                                "render a part (Renderer3D::can_render_part): the whole rendered");
        view->_extent = {};
    }
    // The GI scene's stand-ins for surface materials it has none of yet, drawn before this render's passes (each a
    // render of its own into the frame's commands).
    bake_gi_proxies(scene);
    const std::size_t pipelines_before = _owner->_pipelines.size();
    u64 input_signature = 0;
    const std::array material_outputs{view->texture()};
    struct Refused { // this render's only: they point into its scene
        std::vector<const Scene3D::Draw*>& draws;
        ~Refused() { draws.clear(); }
    } refused{_refused_draws};
    if (!validate_material_inputs(scene, material_outputs, &input_signature, &_refused_draws))
        return false;
    if (!_refused_draws.empty() && !_refused_warned) {
        _refused_warned = true;
        KIN_LOG_WARN_F("render", "3D: draws left out of a render",
                       (LogFields{{.name = "reason", .value = _refusal ? _refusal : ""},
                                  {.name = "draws", .value = std::to_string(_refused_draws.size())}}));
    }
    _refusal = nullptr;
    // A material whose map is this view's picture (a mirror's or a portal's, drawn into its own view) reads white here.
    struct DrawnPicture {
        SDL_GPUTexture*& slot;
        ~DrawnPicture() { slot = nullptr; }
    } drawn_picture{_drawn_picture};
    if (const auto* own = dynamic_cast<const GpuTextureBackend*>(view->texture().backend().get());
        own && own->texture())
        _drawn_picture = own->texture().handle();
    FrameCtx ctx{view, scene, stats};
    ctx.input_signature = input_signature;
    ctx.prepared = prepared;
    if (prepared && !preparation_live(prepared->frame))
        return false;
    // Where every lit material takes the bake's light in place of the GI's, the GI is made for nothing: off.
    std::optional<GiBorrow> unread;
    if (scene.global_illumination.enabled && !_gi_off && gi_unread(scene)) {
        warn_once(_gi_unread_warned, "3D: global illumination is on in a scene with baked lighting that every material "
                                     "in it reads: not made (exact emitters light nothing but through the bake)");
        unread.emplace(*this, nullptr, true);
    }
    setup_frame(ctx);
    if (view->upscaled() && !ctx.taa) {
        _refusal = "the view shades at a lower resolution (ViewOptions3D::render_scale), which needs temporal "
                   "anti-aliasing (Scene3D::taa)";
        return false;
    } // (a scaled view must reconstruct; never silently publish a low-resolution fallback)
    // The multisampled colour and the depth the main pass draws into: TAA (and motion blur) draws into its own.
    if (!ctx.taa && !ensure_drawn_targets(*view)) {
        _refusal = "the view's colour and depth could not be made";
        return false;
    }
    if (!scene.decals().empty()) {
        ctx.decals = _capabilities.decals && _ao_available;
        if (!ctx.decals)
            warn_once(_decals_warned, "3D: decals asked for, but this device cannot draw them: not drawn");
    }
    prepare_decals(ctx);
    ctx.portal_sun = portal_sun_plan(scene, scene.lights.shadow_resolution);
    fit_sun_shadow(ctx);
    choose_point_lights(ctx);
    choose_local_lights(ctx);
    ctx.lights_variant = ctx.lights_variant || ctx.baked; // (the bake is read by the light variants only)
    build_light_grid(ctx);
    cull_and_upload(ctx);
    prepare_particles(ctx);
    ctx.shadow_history = ctx.taa && std::ranges::any_of(_particle_batches, [](const auto& batch) {
                             return batch.look.receives_shadow && batch.look.lit > 0;
                         });
    order_draws(ctx);
    build_local_shadows(ctx);
    ctx.sun_shadow_cached = ctx.shadows && shadow_unchanged(ctx);
    upload_particle_casts(ctx);
    // Only stock mesh shaders define the main pass's velocity output. Colour-only particle/custom shaders must
    // stay off that attachment: masking an undefined shader output does not preserve it on every backend.
    ctx.main_velocity =
        ctx.taa && !view->_post.filter && !scene.ambient_occlusion.enabled && !ctx.contact_wanted && !ctx.occlusion &&
        !ctx.soft_particles && !ctx.sss_wanted && !ctx.fog_sun_wanted && !ctx.fog_volume_wanted && !ctx.decals &&
        !ctx.ssr_wanted && !ctx.cloud_shadow_wanted && _particle_batches.empty() &&
        std::none_of(_refs.begin(), _refs.end(), [](const DrawRef& ref) { return ref.mesh->previous != nullptr; }) &&
        _previous && view->_ao_normals.format() == hdr_format &&
        std::none_of(_refs.begin(), _refs.end(),
                     [](const DrawRef& ref) { return ref.draw->material.shader.backend() != nullptr; });
    const auto config =
        frame_config(*view, scene,
                     {.geometry = (ctx.taa && !ctx.main_velocity) || scene.ambient_occlusion.enabled ||
                                  ctx.contact_wanted || ctx.soft_particles || ctx.fog_sun_wanted || ctx.decals ||
                                  ctx.dof_prepass || ctx.sss_wanted || ctx.cloud_shadow_wanted,
                      .velocity = ctx.taa,
                      .gi = scene.global_illumination.enabled && scene.global_illumination.probes.enabled &&
                            _gi_available && !_gi_off,
                      .ssr = ctx.ssr_wanted,
                      .fog_volume = ctx.fog_volume_wanted});
    if (!prepare_frame_plan(*view, config, scene.debug.graph_reference))
        return false;
    const auto& frame = view->_frame_plan.current();
    stats.graph_reused = view->_frame_plan.reused;
    stats.graph_plan = frame.graph;
    const auto& plan = *frame.graph;
    stats.graph_compile_ms = view->_frame_plan.compile_ms;
    stats.graph_passes = static_cast<u32>(plan.order.size());
    stats.graph_culled_passes = plan.culled_passes;
    begin_commands(ctx);
    probe_copies_pass(ctx);
    struct Resume2D { // on every way out: the 2D draws that follow go on in this frame
        GpuRenderer3D& renderer;
        ~Resume2D() { renderer.resume_2d(); }
    } resume{*this};
    GpuPostFrame3D post{view->_post, view->_options, view->_resolved->texture(), scene.debug.graph_reference};
    const GpuTexture* bloom = nullptr;
    bool metered = false;
    const auto picture = [&]() -> const GpuTexture& { return ctx.shown ? *ctx.shown : view->_scene; };
    using detail::FrameStage3D;
    const auto record = [&](FrameStage3D stage) -> bool {
        switch (stage) {
        case FrameStage3D::Clusters: {
            cluster_pass_gpu(ctx, ctx.occlusion ? 1 : 0);
            return true;
        }
        case FrameStage3D::LocalShadows: {
            return local_shadow_pass(ctx) && portal_sun_pass(ctx);
        }
        case FrameStage3D::GiScene: {
            record_gi_scene(ctx);
            return true;
        }
        case FrameStage3D::GiProbes: {
            record_gi_probes(ctx);
            return true;
        }
        case FrameStage3D::SunShadow: {
            const bool ok = shadow_pass(ctx);
            stats.lights_variant = ctx.lights_variant;
            return ok;
        }
        case FrameStage3D::Clouds: {
            ctx.clouds_ready = clouds(ctx);
            return true;
        }
        case FrameStage3D::Prepass: {
            prepass(ctx);
            stats.taa_main_velocity = ctx.main_velocity;
            return true;
        }
        case FrameStage3D::ScreenSpace:
            screen_space(ctx);
            return true;
        case FrameStage3D::Occluders: {
            if (ctx.occlusion && !ctx.occlusion_second)
                occluder_pass(ctx);
            return true;
        }
        case FrameStage3D::OverlayVelocity: {
            overlay_velocity(ctx);
            return true;
        }
        case FrameStage3D::Subsurface: {
            // Subsurface scattering: its materials' scattered light, spread, before the main pass adds it back.
            ctx.sss_scattered = ctx.sss_wanted && subsurface_pass(ctx);
            return true;
        }
        case FrameStage3D::CloudsTrace: {
            ctx.clouds = clouds_trace(ctx);
            return true;
        }
        case FrameStage3D::Main: {
            ctx.subsurface_mode = ctx.sss_scattered ? 1u : 0u;
            const bool drawn = main_pass(ctx);
            ctx.subsurface_mode = 0;
            return drawn;
        }
        case FrameStage3D::FogSun: {
            if (ctx.fog_sun && !ctx.fog_sun_applied)
                fog_sun_apply(ctx);
            if (ctx.fog_volume && !ctx.fog_volume_applied)
                fog_volume_apply(ctx);
            return true;
        }
        case FrameStage3D::CameraFilter: {
            if (!ctx.geometry_ready)
                return false;
            // resolve_history moves this frame's velocity and normals into the previous-frame slot.
            const auto& normal = ctx.taa && !config.before_temporal ? view->_taa_motion : view->_ao_normals;
            if (!_post.filter(ctx.commands, view->_post, picture(), view->_ao_depth, normal))
                return false;
            ctx.shown = &view->_post.filtered;
            return true;
        }
        case FrameStage3D::TemporalResolve: {
            resolve_history(ctx);
            if (ctx.ssr_wanted)
                ssr_keep_picture(ctx); // (the next frame's reflections read it)
            return true;
        }
        case FrameStage3D::DepthOfField: {
            // The float picture (the resolve's, or an HDR view's own), through the camera's effects.
            if (config.linear)
                ctx.shown = depth_of_field(ctx, picture());
            else if (scene.camera_effects.depth_of_field.enabled || scene.camera_effects.lens_film_or_grade())
                warn_once(_effects_float_warned, "3D: depth of field, lens, film and grade need an HDR view or "
                                                 "temporal anti-aliasing (a float picture): off");
            return true;
        }
        case FrameStage3D::MotionBlur: {
            if (ctx.taa && ctx.shown)
                ctx.shown = motion_blur(ctx, *ctx.shown);
            return true;
        }
        case FrameStage3D::Picking: {
            pick_pass(ctx);
            return true;
        }
        case FrameStage3D::Bloom:
            bloom = _post.bloom(ctx.commands, post, picture(), stats, scene.camera_effects);
            return bloom != nullptr;
        case FrameStage3D::Exposure:
            metered = _post.meter_exposure(ctx.commands, post, picture(), scene.time, stats);
            return true; // manual exposure remains available
        case FrameStage3D::Output:
            return !config.linear || _post.finish_view(ctx.commands, post, picture(), !view->_hdr, ctx.sky_pass, stats,
                                                       scene.camera_effects, bloom, metered);
        }
        return false;
    };
    const auto record_start = std::chrono::steady_clock::now();
    for (u32 i = 0; i < plan.order.size(); ++i) {
        const u32 pass = scene.debug.graph_reference ? i : plan.order[i];
        const auto& operation = frame.operations[pass];
        const PassMarker marker{ctx.commands, _gpu_markers, operation.marker.c_str()};
        const auto pass_start = std::chrono::steady_clock::now();
        const bool recorded = record(operation.stage);
        stats.graph_pass_ms[pass] =
            std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - pass_start).count();
        if (!recorded) {
            view->reset_history();
            return false;
        }
    }
    stats.graph_record_ms =
        std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - record_start).count();
    age_targets(ctx);
    stats.pipelines_made = static_cast<u32>(_owner->_pipelines.size() - pipelines_before);
    view->_resolved->bump_version();
    if (ctx.occlusion && ctx.occlusion_second) {
        view->_occ_read ^= 1; // what the second pass wrote is what the next render's first pass reads
        stats.occlusion = true;
    }
    if (ctx.gpu_clusters && scene.debug.stats_readback) {
        read_cluster_stats(ctx);
    }
    if (_mesh_buffers) {
        const auto pooled = _mesh_buffers->stats();
        stats.shared_mesh_allocated_bytes = pooled.allocated;
        stats.shared_mesh_live_bytes = pooled.live;
        stats.shared_mesh_retired_bytes = pooled.retired;
        stats.shared_mesh_range_reuses = pooled.reused;
        stats.shared_mesh_pages = pooled.pages;
    }
    gi_history.resolved = ctx.gi_resolved;
    return true;
}

Result3D<PickResult3D> GpuRenderer3D::pick(IViewBackend3D& base, Vec2i pixel) {
    auto* view = dynamic_cast<GpuView3D*>(&base);
    if (!view || !view->_pick || !view->_pick_valid)
        return {std::nullopt, {"GPU picking requires a rendered view with picking enabled"}};
    if (pixel.x < 0 || pixel.y < 0 || pixel.x >= view->size().x || pixel.y >= view->size().y)
        return result3d(PickResult3D{});
    // What is recorded so far goes to the GPU first (2D carries on in a new
    // command buffer, as after a read-back).
    if (_owner->_frame) {
        _owner->flush_to_frame();
        _owner->_frame->submit();
        _owner->end_frame();
    }
    std::vector<u8> texel;
    if (!_device->read_texture_region(view->_pick, static_cast<u32>(pixel.x), static_cast<u32>(pixel.y), 1, 1, 16,
                                      texel) ||
        texel.size() < 16) {
        return {std::nullopt, {"GPU picking readback failed"}};
    }
    f32 values[4];
    std::memcpy(values, texel.data(), sizeof(values));
    u32 id = 0;
    std::memcpy(&id, &values[3], sizeof(id));
    if (id == 0) {
        return result3d(PickResult3D{});
    }
    return result3d(PickResult3D{.hit = true, .id = id - 1, .position = {values[0], values[1], values[2]}});
}

} // namespace kin::gpu
