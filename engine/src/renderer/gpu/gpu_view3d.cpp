#include "gpu_device.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <kin/platform/log.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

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
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    // A readback and presentation can submit separate command buffers between two pictures.
    std::erase_if(_reflection_poses, [&](const auto& pose) { return pose.frame + 3 < _owner->_frame_serial; });
#endif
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
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    if (scene.lights.ray_query_shadow.enabled)
        return false;
#endif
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

const GpuTextureBackend* GpuRenderer3D::gpu_texture(const Texture& texture) {
    const auto* backend = texture.backend().get();
    return backend && backend->kind() == ITextureBackend::Kind::Gpu ? static_cast<const GpuTextureBackend*>(backend)
                                                                    : nullptr;
}

const GpuTextureBackend* GpuRenderer3D::post_texture(const Texture& texture, bool attachment) const {
    const auto* gpu = gpu_texture(texture);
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
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    bytes += texture_bytes(view._ray_visibility);
#endif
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
    if (gi.irradiance) {
        const u64 layers = static_cast<u64>(gi.probe_counts[2]) * gi.probe_levels;
        // The native sunlight response keeps a second irradiance tile per probe.
        bytes += layers * gi.irradiance.width() * gi.irradiance.height() * 8;
        bytes += layers * gi.probe_counts[0] * gi.probe_counts[1] * (256 * 4 + 8);
    }
    bytes += gi.light ? static_cast<u64>(gi.light.width()) * gi.light.height() * 16 : 0u;
    bytes += gi.last_light ? static_cast<u64>(gi.last_light.width()) * gi.last_light.height() * 16 : 0u;
    bytes += gi.coverage ? static_cast<u64>(gi.coverage.width()) * gi.coverage.height() * 8 : 0u;
    bytes += gi.raw_coverage ? static_cast<u64>(gi.raw_coverage.width()) * gi.raw_coverage.height() * 4 : 0u;
    bytes += gi.surface_light ? static_cast<u64>(gi.surface_light.width()) * gi.surface_light.height() * 16 : 0u;
    for (const std::shared_ptr<GpuBuffer>& b :
         {gi.owners, gi.seeds, gi.rays, gi.place_list, gi.batch_list, gi.light_list}) {
        bytes += b ? b->size() : 0u;
    }
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    bytes += gi.near_light ? static_cast<u64>(gi.near_light.width()) * gi.near_light.height() * 8 : 0u;
    for (const auto* b : {&gi.near_rays, &gi.near_current, &gi.near_previous})
        bytes += *b ? (*b)->size() : 0u;
#endif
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

void GpuRenderer3D::age_targets(GpuView3D& v, RenderDebugStats3D& stats, TargetUse use) {
    // Used this render: the group's idle count restarts. Idle: it counts up and, on reaching the limit, gives the group
    // back.
    const auto age = [&](u32& idle, bool used, bool held, const auto& release) {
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
    age(v._idle_drawn, !use.taa, v._colour || v._depth, [&] {
        v._colour = {};
        v._depth = {};
    });
    age(v._idle_ao, use.ao, v._ao_raw || v._ao_across || v._ao_upsampled, [&] {
        v._ao_raw = {};
        v._ao_across = {};
        v._ao_upsampled = {};
        v._ao_upsampled_ready = false;
    });
    age(v._idle_contact, use.contact, v._contact_raw || v._contact_across, [&] {
        v._contact_raw = {};
        v._contact_across = {};
    });
    age(v._idle_depth, use.depth, static_cast<bool>(v._ao_depth), [&] {
        v._ao_depth = {};
        v._ao_chain = {};
    });
    // The normals are also the main pass's velocity, and the TAA's last velocity swaps with them while it runs.
    age(v._idle_normals, use.normals, static_cast<bool>(v._ao_normals), [&] { v._ao_normals = {}; });
    age(v._idle_taa, use.taa,
        v._taa_depth || v._taa_history[0] || v._taa_history[1] || v._taa_in || v._taa_sharp || v._taa_motion,
        [&] { release_taa(v); });
    age(v._idle_occlusion, use.occlusion, v._hiz_levels > 0 || v._occ_depth || v._occ_history[0] || v._occ_history[1],
        [&] {
            v._hiz = {};
            v._hiz_levels = 0;
            v._occ_depth = {};
            v._occ_history = {};
            v._occ_layout.clear();
            v._occ_words = 0;
            v._occ_reset = true;
        });
    age(v._idle_gi, use.gi, static_cast<bool>(v._gi.distance), [&] { release_gi(v); });
    age(v._idle_sss, use.subsurface, v._sss_light || v._sss_scattered, [&] {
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
    age(v._idle_dof, use.depth_of_field, v._dof_half || v._dof_result || v._dof_focus[0], [&] {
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
    age(v._idle_blur, use.motion_blur, v._blur_prepared || v._blur_result || v._blur_tiles[0], [&] {
        v._blur_prepared = {};
        v._blur_result = {};
        v._blur_tiles = {};
        v._blur_time_seen = false;
    });
    // The renderer's second gathered buffer (occlusion culling's 12 bytes a triangle of the room) goes when no view has
    // used it.
    const bool second_held = _gcb[1].indices || _gcb[1].scan || _gc_job_history;
    if (use.occlusion) {
        _idle_occlusion_renders = 0;
    } else if (second_held && ++_idle_occlusion_renders >= _release_after) {
        _gcb[1] = {};
        _gc_job_history = {};
        _idle_occlusion_renders = 0;
        ++stats.targets_released;
    }
    stats.feature_bytes = feature_bytes(v);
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
