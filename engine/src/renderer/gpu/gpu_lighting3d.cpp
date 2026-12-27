#include "gpu_lighting3d.hpp"

#include "gpu_device.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_light_maps3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"
#include "gpu_visibility3d.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <kin/core/hash.hpp>
#include <kin/platform/log.hpp>
#include <utility>

namespace kin::gpu {

namespace {

// mesh.frag's: the frame's (slot 0) and the draw's (slot 1). The sizes below
// are those of the std140 blocks in the GLSL (cascade_end and _blend are vec4s):
// change a struct and its shader together.
static_assert(max_shadow_cascades == 4, "mesh.frag's cascade arrays");
struct FrameUniforms {
    f32 sun_direction[4];
    f32 sun_color[4];
    f32 ambient[4];
    f32 ground_ambient[4];
    f32 fill_direction[4];
    f32 fill_color[4];
    f32 flags[4];                                // encode to sRGB, decode textures, shadows, point lights
    f32 eye[4];                                  // the camera, in the scene's world space
    f32 environment[4];                          // intensity, last specular level, specular_aa, 1: environment
    f32 environment_matrix[16];                  // the scene's space to the environment's
    f32 shadow_matrix[max_shadow_cascades * 16]; // a cascade each (one map: the first)
    f32 shadow[4];                               // cascades, receiver plane, texel (uv), sun slope
    f32 cascade_bias[max_shadow_cascades * 4];   // depth bias, normal offset, penumbra scale (texels/depth)
    f32 cascade_end[max_shadow_cascades];        // the view depth where each cascade ends,
    f32 cascade_blend[max_shadow_cascades];      // and where it starts to fade into the next
    f32 cascade_forward[4];                      // the camera's forward
    f32 occlusion[4];                            // 1 with ambient occlusion, 0, 1 / the view's size
    f32 lights[max_lights * 2 * 4];
    f32 gi[4]; // x: 1 when global illumination's probes light the scene (gi_resolve.comp read their light on the view)
    f32 grid[4];      // x: 1 when the light grid lights this pass, y: a tile's side (pixels), z: the first slice's near
                      // depth, w: slices per unit of the log of depth
    f32 grid_size[4]; // x, y: tiles across and down, z: slices, w: cells (where the lists start)
    f32 time[4];      // x: Scene3D::time (seconds), for materials that move (a graph's time); y: 1 without
                      // Scene3D::specular_multiscatter
    f32 probes[4];    // x: the reflection probes this pass reads, y: their last level
    f32 probe[max_reflection_probes3d * 6 * 4]; // six vec4s a probe (prepare_reflections)
    f32 ssr[4]; // x: 1 when this pass reads screen-space reflections, yz: their grid's size, w: their roughness limit
    f32 ssr_pyramid[4]; // x: the previous picture's levels, y: its projection's [1][1], z: level 0's first word, w: its
                        // grid (x + 4096 y)
    f32 ssr_previous[16]; // world to the previous frame's clip space
    f32 portal_sun[4];    // count, shadow texel (uv), sun shadow strength
    PortalSunLight portal[max_portal_sun_maps];
    f32 subsurface[4]; // x: 0 all the light, 1 the main pass's split, 2 the subsurface pass's (kin_subsurface_keep)
    f32 baked[8];      // the baked probes (Scene3D::baked_lighting): their grid's corner and 1 with probes; its size
};
static_assert(sizeof(FrameUniforms) == 4048 && sizeof(FrameUniforms) <= 4096);

// gtao.comp's.
struct OcclusionUniforms {
    f32 view[16];
    f32 unproject_xy[4]; // the inverse projection's a, b, c, d (see gtao.comp)
    f32 unproject_zw[4]; // e, f, g, h
    f32 sizes[4];        // the result's size, the depth's
    f32 shape[4];        // radius, power, pixels a unit spans at depth 1, 1 if orthographic
    f32 detail[4];       // full-weight detail reach beneath the GI lookup offset, contact input available
};
static_assert(sizeof(OcclusionUniforms) == 144);
// ao_blur.comp's.
// ao_depth_chain.comp's.
struct OcclusionChainUniforms {
    f32 unproject_zw[4];
    f32 weights[4]; // x, y: a texel's weight is clamp((farthest - its distance) * x + y, 0, 1)
    u32 sizes[12];  // the levels' sizes (x, y), then padding to 3 vec4
};
static_assert(sizeof(OcclusionChainUniforms) == 80);
struct OcclusionBlurUniforms {
    f32 sizes[4];
    f32 step[4];
    f32 depth[4]; // a view-space z of a depth is (a * depth + b) / (c * depth + d)
};
static_assert(sizeof(OcclusionBlurUniforms) == 48);
// contact.comp's.
struct ContactUniforms {
    f32 view[16];
    f32 projection[16];
    f32 unproject_xy[4];
    f32 unproject_zw[4];
    f32 sizes[4];
    f32 sun[4];   // toward the sun in view space, 1 if orthographic
    f32 shape[4]; // distance, thickness, intensity, steps
};
static_assert(sizeof(ContactUniforms) == 208);

// The light whose numbers (local_a, local_b) map `m` takes (kin_local_light).
u32 local_light_of(u32 m) {
    return m < max_spot_shadow_maps ? m : max_spot_shadow_maps + (m - max_spot_shadow_maps) / cube_faces;
}

} // namespace

// Whether a cube's six projections are the ones the shader derives from its light (cube_face_view's: a right angle and
// its guard band from `position` along each axis, Mat4f::look_at's up), to a thousandth.
bool standard_cube(std::span<const LocalShadowView3D, cube_faces> faces, Vec3f position) {
    static const Vec3f axes[cube_faces] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (u32 f = 0; f < cube_faces; ++f) {
        const LocalShadowView3D& v = faces[f];
        const Vec3f up = std::abs(axes[f].y) > 0.99f ? Vec3f{0.0f, 0.0f, -1.0f} : Vec3f{0.0f, 1.0f, 0.0f};
        const f32 fov = 2.0f * std::atan(v.tan_half) * (180.0f / 3.14159265f);
        const Mat4f want =
            Mat4f::perspective(fov, 1.0f, v.near_plane, v.far_plane) * Mat4f::look_at(position, position + axes[f], up);
        for (u32 i = 0; i < 16; ++i) {
            if (!(std::abs(want.m[i] - v.view_projection.m[i]) <= 1e-3f * (1.0f + std::abs(want.m[i])))) {
                return false;
            }
        }
    }
    return true;
}

// Map `m`'s entries in the block: its view (a spot's matrix, a cube's light), its light's numbers, its place.
void put_local_map(LocalLightUniforms& lu, u32 m, const LocalShadowView3D& v, u32 resolution, f32 side, Vec3f position,
                   f32 bias, f32 normal_offset, f32 softness, f32 fade, u32 layer, u32 x, u32 y) {
    if (m < max_spot_shadow_maps) {
        std::memcpy(lu.local_matrix + 16 * m, v.view_projection.m, 16 * sizeof(f32));
    } else {
        put(lu.local_p + 4 * ((m - max_spot_shadow_maps) / cube_faces), position, v.tan_half);
    }
    const f32 r = static_cast<f32>(resolution);
    const u32 light = local_light_of(m);
    put(lu.local_a + 4 * light, {r / side, 2.0f * v.tan_half / r, v.near_plane}, v.far_plane);
    put(lu.local_b + 4 * light, {bias, normal_offset, softness}, fade);
    put(lu.local_c + 4 * m, {static_cast<f32>(x) / side, static_cast<f32>(y) / side, static_cast<f32>(layer)}, 0.0f);
}

bool GpuRenderer3D::global_illumination_lit(IViewBackend3D& base) const {
    const auto* view = dynamic_cast<const GpuView3D*>(&base);
    return view && view->_gi.lit && view->_gi.irradiance;
}

bool GpuRenderer3D::ensure_ao_targets(GpuView3D& view, bool half, bool want_ao, bool want_contact, bool velocity) {
    const u32 w = static_cast<u32>(view._size.x), h = static_cast<u32>(view._size.y);
    const SDL_GPUTextureFormat normals_format = velocity ? hdr_format : ao_normal_format;
    const u32 aw = half ? std::max(1u, (w + 1) / 2) : w, ah = half ? std::max(1u, (h + 1) / 2) : h;
    const auto sized = [](const GpuTexture& t, u32 tw, u32 th) { return t && t.width() == tw && t.height() == th; };
    const bool have_base =
        sized(view._ao_depth, w, h) && view._ao_normals && view._ao_normals.format() == normals_format;
    const bool have_ao = !want_ao || (sized(view._ao_raw, aw, ah) && view._ao_across);
    const bool reconstruct = want_ao && (aw != w || ah != h) && _ao_upsample_pipeline;
    const bool have_upsample = !reconstruct || sized(view._ao_upsampled, w, h);
    if (want_ao && !reconstruct) {
        view._ao_upsampled = {};
        view._ao_upsampled_ready = false;
    }
    const bool have_contact = !want_contact || (sized(view._contact_raw, w, h) && view._contact_across);
    if (have_base && have_ao && have_contact && have_upsample) {
        return true;
    }
    try {
        constexpr SDL_GPUTextureUsageFlags stored =
            SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
        if (!have_base) {
            GpuTexture depth = _device->create_target(
                w, h, _ao_depth_format, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
            GpuTexture normals = _device->create_target(
                w, h, normals_format, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
            view._ao_depth = std::move(depth);
            view._ao_normals = std::move(normals);
        }
        if (!have_ao) {
            // The blur goes raw -> across -> raw: the second pass writes over the first dispatch's result, which
            // nothing reads again, so the result is in _ao_raw and two textures do.
            GpuTexture raw = _device->create_target(aw, ah, ao_format, stored);
            GpuTexture across = _device->create_target(aw, ah, ao_format, stored);
            view._ao_raw = std::move(raw);
            view._ao_across = std::move(across);
        }
        if (!have_upsample) {
            view._ao_upsampled = _device->create_target(w, h, ao_format, stored);
            view._ao_upsampled_ready = false;
        }
        if (!have_contact) {
            GpuTexture raw = _device->create_target(w, h, contact_format, stored);
            GpuTexture across = _device->create_target(w, h, contact_format, stored);
            view._contact_raw = std::move(raw);
            view._contact_across = std::move(across);
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: ambient occlusion targets not made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        for (GpuTexture* texture : {&view._ao_chain, &view._ao_depth, &view._ao_normals, &view._ao_raw,
                                    &view._ao_across, &view._ao_upsampled, &view._contact_raw, &view._contact_across}) {
            *texture = {};
        }
        view._ao_upsampled_ready = false;
        return false;
    }
    // Made now rather than on the first draw, as the view's own.
    for (const bool cull : {true, false}) {
        if (velocity) {
            for (const bool mask : {false, true}) {
                velocity_pipeline(_ao_depth_format, cull, mask);
                velocity_pipeline(_depth_format, cull, mask);
                if (_taa_retained_available) { // (a retained table's copies: prepass_velocity_indexed.vert)
                    velocity_pipeline(_ao_depth_format, cull, mask, false, nullptr, false, true);
                    velocity_pipeline(_depth_format, cull, mask, false, nullptr, false, true);
                }
            }
        } else {
            pipeline(ao_normal_format, 1, cull, Pass::Prepass, false);
            pipeline(ao_normal_format, 1, cull, Pass::Prepass, true);
        }
    }
    return true;
}

bool GpuRenderer3D::build_ao_chain(SDL_GPUCommandBuffer* commands, GpuView3D& view, const Mat4f& projection,
                                   f32 radius) {
    const PassMarker marker{commands, _gpu_markers, "kin3d.ao_depth_chain"};
    if (!_gtao_chain_pipeline || !_ao_chain_pipeline) {
        return false;
    }
    // (Made the targets' size; built over the part renders fill.)
    const u32 tw = view._ao_depth.width(), th = view._ao_depth.height();
    const u32 w = std::min(tw, static_cast<u32>(view.extent().x)), h = std::min(th, static_cast<u32>(view.extent().y));
    if (!view._ao_chain || view._ao_chain.width() != tw || view._ao_chain.height() != th) {
        try {
            view._ao_chain = _device->create_target(
                tw, th, hiz_format, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE,
                SDL_GPU_SAMPLECOUNT_1, ao_chain_levels);
        } catch (const std::exception& e) {
            KIN_LOG_WARN_F("render", "3D: the occlusion's depth chain not made",
                           (LogFields{{.name = "reason", .value = e.what()}}));
            view._ao_chain = {};
            return false;
        }
    }
    const Unprojection unproject = unproject_coefficients(projection);
    OcclusionChainUniforms u{};
    std::memcpy(u.unproject_zw, unproject.zw, sizeof(unproject.zw));
    // The weights of a texel in the average (the falloff of gtao_chain.comp, over XeGTAO's 0.75 of the radius): a texel
    // nearer than the farthest of its four by the range counts for nothing.
    const f32 effect = 0.75f * radius;
    const f32 range = 0.615f * effect;
    u.weights[0] = -1.0f / range;
    u.weights[1] = (effect - range) / range + 1.0f;
    for (u32 level = 0; level < ao_chain_levels; ++level) {
        u.sizes[2 * level] = std::max(1u, w >> level);
        u.sizes[2 * level + 1] = std::max(1u, h >> level);
    }
    SDL_GPUStorageTextureReadWriteBinding out[ao_chain_levels];
    for (u32 level = 0; level < ao_chain_levels; ++level) {
        out[level] = {view._ao_chain.handle(), level, 0, false};
    }
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, out, ao_chain_levels, nullptr, 0);
    if (!pass) {
        return false;
    }
    const SDL_GPUTextureSamplerBinding depth{view._ao_depth.handle(), _point_sampler};
    SDL_BindGPUComputePipeline(pass, _ao_chain_pipeline);
    SDL_BindGPUComputeSamplers(pass, 0, &depth, 1);
    SDL_PushGPUComputeUniformData(commands, 0, &u, sizeof(u));
    SDL_DispatchGPUCompute(pass, (w + 15) / 16, (h + 15) / 16, 1);
    SDL_EndGPUComputePass(pass);
    return true;
}

void GpuRenderer3D::compute_occlusion(SDL_GPUCommandBuffer* commands, GpuView3D& view, const Camera3D& camera,
                                      const Mat4f& projection, const AmbientOcclusion3D& ao, f32 detail_reach,
                                      bool gi_contacts, RenderDebugStats3D& stats, bool blur_too) {
    const PassMarker marker{commands, _gpu_markers, "kin3d.ao"};
    view._ao_upsampled_ready = false;
    const Unprojection unproject = unproject_coefficients(projection);
    // Over the part renders fill (the view's extent; half of it at half resolution), in targets the view's size.
    const bool half =
        view._ao_raw.width() != view._ao_depth.width() || view._ao_raw.height() != view._ao_depth.height();
    const Vec2i full = view.extent();
    const Vec2i part = half ? Vec2i{std::max(1, (full.x + 1) / 2), std::max(1, (full.y + 1) / 2)} : full;
    const f32 w = static_cast<f32>(part.x), h = static_cast<f32>(part.y);
    const f32 depth_w = static_cast<f32>(full.x), depth_h = static_cast<f32>(full.y);
    _chain_ready = false;
    SDL_GPUTextureSamplerBinding depth{view._ao_depth.handle(), _point_sampler};
    const auto dispatch = [&](SDL_GPUComputePipeline* pipeline, const GpuTexture& target, const GpuTexture& second,
                              const void* uniforms, u32 bytes) {
        const std::array<SDL_GPUTextureSamplerBinding, 2> inputs{
            depth, SDL_GPUTextureSamplerBinding{second.handle(), _point_sampler}};
        if (compute_pass(commands, pipeline, target, inputs, uniforms, bytes, part)) {
            ++stats.ao_dispatches;
        }
    };
    OcclusionUniforms u{};
    std::memcpy(u.unproject_xy, unproject.xy, sizeof(unproject.xy));
    std::memcpy(u.unproject_zw, unproject.zw, sizeof(unproject.zw));
    std::memcpy(u.view, camera.view().m, sizeof(u.view));
    const f32 sizes[4] = {w, h, depth_w, depth_h};
    std::memcpy(u.sizes, sizes, sizeof(sizes));
    // Pixels a unit spans at distance 1 (an orthographic view: at any distance).
    const f32 shape[4] = {std::max(ao.radius, 0.001f), std::max(ao.intensity, 0.0f),
                          projection.at(1, 1) * 0.5f * depth_h,
                          camera.projection == Projection3D::Orthographic ? 1.0f : 0.0f};
    std::memcpy(u.shape, shape, sizeof(shape));
    u.detail[0] = std::clamp(detail_reach, 0.001f, u.shape[0]);
    u.detail[1] = gi_contacts ? 1.0f : 0.0f;
    const auto horizons = [&](SDL_GPUComputePipeline* pipeline, const GpuTexture& input) {
        const std::array<SDL_GPUTextureSamplerBinding, 3> inputs{
            SDL_GPUTextureSamplerBinding{input.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{view._ao_normals.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{gi_contacts ? view._gi.coverage.handle() : _owner->_white.handle(),
                                         _point_sampler}};
        return compute_pass(commands, pipeline, view._ao_raw, inputs, &u, sizeof(u), part);
    };
    const bool use_chain = static_cast<u64>(depth_w) * static_cast<u64>(depth_h) >= ao_chain_min_pixels;
    if (use_chain && build_ao_chain(commands, view, projection, u.shape[0])) {
        const PassMarker gtao_marker{commands, _gpu_markers, "kin3d.ao_horizons"};
        // The chain stands in for the depth as the first input.
        if (horizons(_gtao_chain_pipeline, view._ao_chain)) {
            ++stats.ao_dispatches;
            stats.ao_chain_built = 1;
            // The blurs (this one's, the contact shadows', the merged) read the chain's first level instead of the
            // depth.
            _chain_ready = _ao_blur_chain_pipeline && _ao_blur_both_chain_pipeline && _contact_blur_chain_pipeline;
            if (_chain_ready) {
                depth.texture = view._ao_chain.handle();
            }
        }
    } else {
        const PassMarker gtao_marker{commands, _gpu_markers, "kin3d.ao_horizons"};
        if (horizons(_gtao_pipeline, view._ao_depth))
            ++stats.ao_dispatches;
    }
    if (!blur_too) {
        return;
    }

    OcclusionBlurUniforms blur{};
    std::memcpy(blur.sizes, sizes, sizeof(sizes));
    std::memcpy(blur.depth, unproject.zw, sizeof(unproject.zw));
    blur.step[0] = 1.0f;
    SDL_GPUComputePipeline* const blur_pipeline = _chain_ready ? _ao_blur_chain_pipeline : _ao_blur_pipeline;
    {
        const PassMarker blur_marker{commands, _gpu_markers, "kin3d.ao_blur_x"};
        dispatch(blur_pipeline, view._ao_across, view._ao_raw, &blur, sizeof(blur));
    }
    blur.step[0] = 0.0f;
    blur.step[1] = 1.0f;
    {
        const PassMarker blur_marker{commands, _gpu_markers, "kin3d.ao_blur_y"};
        dispatch(blur_pipeline, view._ao_raw, view._ao_across, &blur, sizeof(blur));
    }
    if (_ao_upsample_pipeline && view._ao_upsampled && half) {
        const PassMarker upsample_marker{commands, _gpu_markers, "kin3d.ao_upsample"};
        const std::array<SDL_GPUTextureSamplerBinding, 3> inputs{
            SDL_GPUTextureSamplerBinding{view._ao_depth.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{view._ao_normals.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{view._ao_raw.handle(), _point_sampler}};
        view._ao_upsampled_ready =
            compute_pass(commands, _ao_upsample_pipeline, view._ao_upsampled, inputs, &u, sizeof(u), full);
        if (view._ao_upsampled_ready)
            ++stats.ao_dispatches;
    }
}

void GpuRenderer3D::compute_contact_shadows(SDL_GPUCommandBuffer* commands, GpuView3D& view, const Camera3D& camera,
                                            const Mat4f& projection, const ContactShadows3D& contact, const Vec3f& sun,
                                            RenderDebugStats3D& stats, bool blur_too) {
    const Unprojection unproject = unproject_coefficients(projection);
    const f32 w = static_cast<f32>(view._contact_raw.width()), h = static_cast<f32>(view._contact_raw.height());
    SDL_GPUTextureSamplerBinding depth{
        view._ao_depth.handle(), _point_sampler}; // (the march reads the depth; its blur the chain, when there is one)
    const auto dispatch = [&](SDL_GPUComputePipeline* pipeline, const GpuTexture& target, const GpuTexture& second,
                              const void* uniforms, u32 bytes) {
        const std::array<SDL_GPUTextureSamplerBinding, 2> inputs{
            depth, SDL_GPUTextureSamplerBinding{second.handle(), _point_sampler}};
        if (compute_pass(commands, pipeline, target, inputs, uniforms, bytes)) {
            ++stats.contact_dispatches;
        }
    };
    ContactUniforms u{};
    std::memcpy(u.view, camera.view().m, sizeof(u.view));
    std::memcpy(u.projection, projection.m, sizeof(u.projection));
    std::memcpy(u.unproject_xy, unproject.xy, sizeof(unproject.xy));
    std::memcpy(u.unproject_zw, unproject.zw, sizeof(unproject.zw));
    const f32 sizes[4] = {w, h, w, h};
    std::memcpy(u.sizes, sizes, sizeof(sizes));
    const Vec3f to_sun = normalize(camera.view().apply_vector(normalize(sun)));
    const f32 sun_view[4] = {to_sun.x, to_sun.y, to_sun.z,
                             camera.projection == Projection3D::Orthographic ? 1.0f : 0.0f};
    std::memcpy(u.sun, sun_view, sizeof(sun_view));
    const f32 shape[4] = {std::max(contact.distance, 0.001f), std::max(contact.thickness, 0.001f),
                          std::clamp(contact.intensity, 0.0f, 1.0f),
                          static_cast<f32>(std::clamp<u32>(contact.steps, min_contact_steps, max_contact_steps))};
    std::memcpy(u.shape, shape, sizeof(shape));
    dispatch(_contact_pipeline, view._contact_raw, view._ao_normals, &u, sizeof(u));
    if (!blur_too) {
        return;
    }

    // The AO's blur, depth-aware, on a full-size result.
    OcclusionBlurUniforms blur{};
    std::memcpy(blur.sizes, sizes, sizeof(sizes));
    std::memcpy(blur.depth, unproject.zw, sizeof(unproject.zw));
    blur.step[0] = 1.0f;
    SDL_GPUComputePipeline* const blur_pipeline = _chain_ready ? _contact_blur_chain_pipeline : _contact_blur_pipeline;
    depth.texture = _chain_ready ? view._ao_chain.handle() : view._ao_depth.handle();
    dispatch(blur_pipeline, view._contact_across, view._contact_raw, &blur, sizeof(blur));
    std::swap(view._contact_raw, view._contact_across);
}

void GpuRenderer3D::blur_screen_space_both(SDL_GPUCommandBuffer* commands, GpuView3D& view, const Mat4f& projection,
                                           RenderDebugStats3D& stats, bool reference) {
    // ao_blur_both.comp: the occlusion's and the contact shadows' two blur dispatches as one each (the same size, so
    // the same depth weights). Each feature is counted for the dispatches it is in.
    const Unprojection unproject = unproject_coefficients(projection);
    const f32 w = static_cast<f32>(view._ao_raw.width()), h = static_cast<f32>(view._ao_raw.height());
    const f32 sizes[4] = {w, h, static_cast<f32>(view._ao_depth.width()), static_cast<f32>(view._ao_depth.height())};
    OcclusionBlurUniforms blur{};
    std::memcpy(blur.sizes, sizes, sizeof(sizes));
    std::memcpy(blur.depth, unproject.zw, sizeof(unproject.zw));
    const auto dispatch = [&](const GpuTexture& ao_into, const GpuTexture& ao_from, const GpuTexture& contact_into,
                              const GpuTexture& contact_from) {
        const std::array<SDL_GPUTextureSamplerBinding, 3> inputs{
            SDL_GPUTextureSamplerBinding{_chain_ready ? view._ao_chain.handle() : view._ao_depth.handle(),
                                         _point_sampler},
            SDL_GPUTextureSamplerBinding{ao_from.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{contact_from.handle(), _point_sampler}};
        if (reference) {
            // Split the same two axes. The standalone contact path normally blurs only horizontally.
            const std::array ao{inputs[0], inputs[1]};
            const std::array contact{inputs[0], inputs[2]};
            if (compute_pass(commands, _chain_ready ? _ao_blur_chain_pipeline : _ao_blur_pipeline, ao_into, ao, &blur,
                             sizeof(blur)))
                ++stats.ao_dispatches;
            if (compute_pass(commands, _chain_ready ? _contact_blur_chain_pipeline : _contact_blur_pipeline,
                             contact_into, contact, &blur, sizeof(blur)))
                ++stats.contact_dispatches;
            return;
        }
        if (compute_pass_two(commands, _chain_ready ? _ao_blur_both_chain_pipeline : _ao_blur_both_pipeline, ao_into,
                             contact_into, inputs, &blur, sizeof(blur))) {
            ++stats.ao_dispatches;
            ++stats.contact_dispatches;
            ++stats.blur_merged;
        }
    };
    blur.step[0] = 1.0f;
    dispatch(view._ao_across, view._ao_raw, view._contact_across, view._contact_raw);
    blur.step[0] = 0.0f;
    blur.step[1] = 1.0f;
    dispatch(view._ao_raw, view._ao_across, view._contact_raw, view._contact_across);
}

GridLight grid_light(const PointLightSource3D& l, f32 shadow_layer) {
    GridLight g{};
    put(g.at, l.position, l.radius);
    const f32 size = std::max(l.size, 0.01f);
    put_color(g.colour, l.color, size * size);
    put(g.axis, {}, -2.0f);
    put(g.cone, {0.0f, shadow_layer, 0.0f}, 0.0f);
    return g;
}

GridLight grid_light(const SpotLightSource3D& l, f32 shadow_layer) {
    const SpotCone3D cone = spot_cone(l);
    GridLight g{};
    put(g.at, l.position, l.radius);
    const f32 size = std::max(l.size, 0.01f);
    put_color(g.colour, l.color, size * size);
    put(g.axis, cone.axis, cone.cos_outer);
    put(g.cone, {cone.scale, shadow_layer, 0.0f}, 0.0f);
    return g;
}

GridLight PortalLamp::packed() const {
    GridLight g;
    put(g.at, image.position, image.radius);
    const f32 size = std::max(image.size, .01f);
    put_color(g.colour, image.color, size * size);
    const auto cone = spot_cone(image);
    // A projected point has constant angular weight and uses a single perspective map.
    put(g.axis, point ? Vec3f{} : cone.axis, point ? -1.f : cone.cos_outer);
    put(g.cone, {point ? 1.f : cone.scale, f32(slot), f32(link + 1)}, point ? 1.f : 0.f);
    return g;
}

std::vector<PortalLamp> portal_lamps(const Scene3D& scene, const PortalSunPlan& plan, const GpuFrustum* camera,
                                     bool baked, std::size_t limit) {
    std::vector<PortalLamp> lamps;
    if (!limit)
        return lamps;
    for (u32 i = 0; i < plan.count; ++i) {
        const auto& [entry, exit] = plan.links[i];
        const f32 width = plan.lights[i].direction[3], height = plan.lights[i].aperture[0];
        const Quatf turn = portal_rotation(exit, entry);
        const auto consider = [&](const auto& source, u32 index) {
            const f32 intensity = std::max({source.color.r, source.color.g, source.color.b});
            if (!(intensity > 0 && source.radius > 0) || (baked && source.bake == LightBake3D::Baked))
                return;
            const Vec3f p = exit.rotation.conjugate().rotate(source.position - exit.position);
            if (!(p.z > 1e-4f && p.z < source.radius))
                return;
            const Vec3f nearest{std::max(std::abs(p.x) - width, 0.f), std::max(std::abs(p.y) - height, 0.f), p.z};
            const f32 distance = length(nearest);
            if (distance >= source.radius)
                return;
            const Vec3f position = entry.position + turn.rotate(source.position - exit.position);
            if (camera && scene.cull && !sphere_in(*camera, position, source.radius))
                return;
            SpotLightSource3D image;
            constexpr bool spot = requires { source.direction; };
            if constexpr (spot) {
                const auto cone = spot_cone(source);
                const Vec3f axis = exit.rotation.conjugate().rotate(cone.axis);
                // Maximum projection onto the axis over the rectangle, versus the shortest distance.
                if (-dot(p, axis) + width * std::abs(axis.x) + height * std::abs(axis.y) <= cone.cos_outer * distance)
                    return;
                image = source;
                image.direction = turn.rotate(cone.axis);
            } else {
                image.color = source.color;
                image.radius = source.radius;
                image.size = source.size;
                image.volumetric = source.volumetric;
                image.shadow_enabled = source.shadow_enabled;
                image.shadow_resolution = source.shadow_resolution;
                image.shadow_bias = source.shadow_bias;
                image.shadow_normal_offset = source.shadow_normal_offset;
                image.shadow_near_plane = source.shadow_near_plane;
                image.shadow_distance = source.shadow_distance;
                image.shadow_softness = source.shadow_softness;
            }
            image.position = position;
            const f32 strength =
                shadow_importance(intensity, image.radius, position, image.radius, scene.camera.position);
            const auto before =
                std::ranges::find_if(lamps, [&](const PortalLamp& l) { return l.importance < strength; });
            if (lamps.size() < limit || before != lamps.end()) {
                const u64 name = source.id ? (1ull << 32) | source.id : u64(index) + 1;
                const u64 key = (u64(i) << 48) | (u64(spot) << 40) | name;
                lamps.insert(before, PortalLamp{image, i, !spot, key, strength});
                if (lamps.size() > limit)
                    lamps.pop_back();
            }
        };
        // A lamp outside the camera frustum can light a visible surface through an off-screen exit.
        for (u32 j = 0; j < scene.lights.points.size(); ++j)
            consider(scene.lights.points[j], j);
        for (u32 j = 0; j < scene.lights.spots.size(); ++j)
            consider(scene.lights.spots[j], j);
    }
    return lamps;
}

// Camera motion can reorder the images. Exclude the map slot, link index and flags.
u64 portal_lamp_image_hash(const GridLight& image) {
    return hash_bytes(&image, offsetof(GridLight, cone) + sizeof(f32));
}

PortalLampRegions portal_lamp_regions(const PortalSunPlan& plan, std::span<const GridLight> images) {
    PortalLampRegions regions{};
    for (const GridLight& image : images) {
        const u32 i = u32(image.cone[2]) - 1;
        auto& region = regions[i];
        if (!region.reach) {
            const auto& link = plan.links[i];
            region.centre = link.entry.position;
            region.key = hash_bytes(&link, sizeof(link));
        }
        region.reach = std::max(region.reach, image.at[3]);
        region.key += portal_lamp_image_hash(image);
    }
    return regions;
}

bool contains_region(const PortalLampRegions& regions, const PortalLampRegion& region) {
    return std::ranges::any_of(regions, [&](const auto& r) { return r.reach > 0 && r.key == region.key; });
}

namespace {
// Fit each axis of the off-axis perspective to the common opening, including a PCF guard band.
// A slit gets the same number of shadow samples across it as a square opening.
LocalShadowView3D portal_lamp_view(const PortalLamp& lamp, const PortalSunPlan& plan, u32 resolution) {
    const auto& entry = plan.links[lamp.link].entry;
    const auto& aperture = plan.lights[lamp.link];
    const auto& light = lamp.image;
    const Vec3f forward = entry.rotation.rotate({0, 0, 1}), up = entry.rotation.rotate({0, 1, 0});
    const Mat4f view = Mat4f::look_at(light.position, light.position + forward, up);
    const Vec3f centre = view.apply(entry.position);
    const f32 guard = 1.f + 2.f * shadow_guard_texels / f32(resolution);
    const f32 x = aperture.direction[3] * guard, y = aperture.aperture[0] * guard;
    LocalShadowView3D v;
    v.tan_half = std::max(x, y) / -centre.z; // conservative texel size for depth bias
    v.near_plane = std::max(light.shadow_near_plane, .001f);
    v.far_plane = std::max(local_shadow_far(light.shadow_distance, light.radius), 2 * v.near_plane);
    Mat4f projection = Mat4f::perspective(90, 1, v.near_plane, v.far_plane);
    projection.at(0, 0) = -centre.z / x;
    projection.at(1, 1) = -centre.z / y;
    projection.at(0, 2) = centre.x / x;
    projection.at(1, 2) = centre.y / y;
    v.view_projection = projection * view;
    return v;
}
} // namespace

void GpuRenderer3D::choose_local_lights(FrameCtx& ctx) {
    const Scene3D& scene = ctx.scene;
    const Lights3D& lights = scene.lights;
    RenderDebugStats3D& stats = ctx.stats;
    stats.spot_slot.fill(-1);
    stats.point_slot.fill(-1);
    _local_views.clear();
    ctx.spots.clear();
    ctx.lights_variant = false;
    ctx.moon_cascades = 0;
    ctx.lu = {};
    LocalLightUniforms& lu = ctx.lu;

    // The spot lights that reach the view: the strongest and nearest first, as the point lights are chosen.
    {
        std::vector<std::pair<f32, u32>> reaching;
        for (u32 i = 0; i < static_cast<u32>(lights.spots.size()); ++i) {
            const SpotLightSource3D& light = lights.spots[i];
            if (light.radius <= 0.0f || light.color.r + light.color.g + light.color.b <= 0.0f ||
                (ctx.baked && light.bake == LightBake3D::Baked)) {
                continue;
            }
            Vec3f c;
            f32 r;
            spot_bounding_sphere(light, c, r);
            if (ctx.scenes[0] && ctx.scene.cull && !sphere_in(ctx.frustums[0], c, r)) {
                continue;
            }
            const f32 strength = std::max({light.color.r, light.color.g, light.color.b});
            const f32 distance = std::max(1.0f, length(light.position - scene.camera.position) - light.radius);
            reaching.push_back({strength / (distance * distance), i});
        }
        std::stable_sort(reaching.begin(), reaching.end(),
                         [](const auto& a, const auto& b) { return a.first > b.first; });
        reaching.resize(std::min<std::size_t>(reaching.size(), ctx.grid_possible ? max_grid_lights : max_spot_lights));
        for (const auto& [strength, i] : reaching) {
            ctx.spots.push_back(i);
        }
        stats.spots = static_cast<u32>(ctx.spots.size());
    }

    const bool sun_filter = (lights.sun_shadow_strength > 0 && lights.sun_shadow_strength < 1) ||
                            (lights.sun_shadow_angle > 0 && ctx.shadows);
    if (ctx.surface_only) {
        ctx.spot_layers.assign(ctx.spots.size(), -1.f);
        ctx.point_layers.assign(ctx.chosen.size(), -1.f);
        for (u32 k = 0; k < std::min<u32>(static_cast<u32>(ctx.spots.size()), max_spot_lights); ++k) {
            const auto& light = lights.spots[ctx.spots[k]];
            const auto cone = spot_cone(light);
            auto* o = lu.spots + 16 * k;
            put(o, light.position, light.radius);
            const f32 size = std::max(light.size, .01f);
            put_color(o + 4, light.color, size * size);
            put(o + 8, cone.axis, cone.cos_outer);
            put(o + 12, {cone.scale, -1.f, 0}, 0);
        }
        for (u32 i = 0; i < max_lights; ++i)
            lu.point_shadow[4 * i] = -1.f;
        lu.counts[0] = static_cast<f32>(std::min<std::size_t>(ctx.spots.size(), max_spot_lights));
        lu.counts[3] = std::clamp(lights.sun_shadow_strength, 0.f, 1.f);
        ctx.lights_variant = _lights_available && (!ctx.spots.empty() || ctx.chosen.size() > max_lights || sun_filter);
        return;
    }
    // Which of them, and of the point lights in view, have a shadow map: the most important, kept while they stay among
    // them.
    const bool maps_possible =
        _lights_available && _shadow_format != SDL_GPU_TEXTUREFORMAT_INVALID && _shadow_shader && _shadow_vertex_shader;
    const u32 spot_cap = std::min(lights.max_shadowed_spots, max_spot_shadow_maps);
    const u32 point_cap = std::min(lights.max_shadowed_points, max_point_shadow_maps);
    const bool asked = std::any_of(lights.spots.begin(), lights.spots.end(),
                                   [](const SpotLightSource3D& l) { return l.shadow_enabled; }) ||
                       std::any_of(lights.points.begin(), lights.points.end(),
                                   [](const PointLightSource3D& l) { return l.shadow_enabled; });
    // (Not for a fill light whose light is in the bake: it is not drawn, so nothing would read its shadow.)
    const bool moon_asked = lights.fill_shadow.enabled && lights.fill_shadow.strength > 0.0f &&
                            !(ctx.baked && lights.fill.bake == LightBake3D::Baked) &&
                            lights.fill.color.r + lights.fill.color.g + lights.fill.color.b > 0.0f &&
                            length_squared(lights.fill.direction) > 0.0f;
    const bool needs_variant = !ctx.spots.empty() || asked || moon_asked || sun_filter;
    if (needs_variant && !_lights_available) {
        warn_once(_lights_warned, "3D: extended lighting shaders unavailable, using basic lights and sun shadows");
    }
    std::vector<i32> spot_slot_of(ctx.spots.size(), -1), point_slot_of(ctx.chosen.size(), -1);
    if (maps_possible && asked) {
        std::vector<ShadowRequest3D> requests;
        // Spots.
        _spot_slots.held.resize(spot_cap, 0);
        _point_slots.held.resize(point_cap, 0);
        // (Slots kept by frames: every view of a frame asks within it; a light no view chose this frame or the two
        // before frees its slot. One that is not in the scene at all frees it now: its key may be another light's
        // next, and its map would only keep a place in the array.)
        _spot_slots.now = _point_slots.now = _owner->_frame_serial + 1;
        _spot_slots.keep = _point_slots.keep = 2;
        const auto in_scene = [&](u64 key) {
            const u64 kind = key >> 48, name = key & ((1ull << 48) - 1);
            const auto named = [&](const auto& list) {
                for (u32 i = 0; i < list.size(); ++i)
                    if (list[i].shadow_enabled && name == (list[i].id != 0 ? (1ull << 32) | list[i].id : u64(i) + 1))
                        return true;
                return false;
            };
            return kind == 1 ? named(lights.spots) : kind == 2 && named(lights.points);
        };
        for (auto* slots : {&_spot_slots, &_point_slots})
            for (u64& held : slots->held)
                if (held != 0 && !in_scene(held))
                    held = 0;
        for (u32 k = 0; k < ctx.spots.size(); ++k) {
            const SpotLightSource3D& l = lights.spots[ctx.spots[k]];
            Vec3f c;
            f32 r;
            spot_bounding_sphere(l, c, r);
            const u64 key = (1ull << 48) | (l.id != 0 ? (1ull << 32) | l.id : static_cast<u64>(ctx.spots[k]) + 1);
            requests.push_back(
                {l.shadow_enabled ? key : 0u, shadow_importance(std::max({l.color.r, l.color.g, l.color.b}), l.radius,
                                                                c, r, scene.camera.position)});
        }
        assign_shadow_slots(_spot_slots, requests, shadow_hysteresis, spot_slot_of);
        // Point lights (those the camera reaches: `chosen`).
        requests.clear();
        for (const auto& [strength, light] : ctx.chosen) {
            const u32 index = static_cast<u32>(light - lights.points.data());
            const u64 key = (2ull << 48) | (light->id != 0 ? (1ull << 32) | light->id : static_cast<u64>(index) + 1);
            requests.push_back(
                {light->shadow_enabled ? key : 0u,
                 shadow_importance(std::max({light->color.r, light->color.g, light->color.b}), light->radius,
                                   light->position, light->radius, scene.camera.position)});
        }
        assign_shadow_slots(_point_slots, requests, shadow_hysteresis, point_slot_of);
    } else {
        _spot_slots.held.assign(spot_cap, 0);
        _point_slots.held.assign(point_cap, 0);
    }
    bool any_spot_map = false, any_point_map = false;
    for (const i32 s : spot_slot_of) {
        any_spot_map = any_spot_map || s >= 0;
    }
    for (const i32 s : point_slot_of) {
        any_point_map = any_point_map || s >= 0;
    }
    // The array's side: the largest map of the lights that have one this render, not of every light that asks (one out
    // of view kept a 4096 array for 1024 maps). It grows at once, and shrinks (made again) once a smaller one has done
    // for _release_after renders in a row, so lights coming and going do not remake it.
    u32 side = 0;
    for (u32 k = 0; k < ctx.spots.size(); ++k) {
        side = spot_slot_of[k] >= 0 ? std::max(side, local_resolution(lights.spots[ctx.spots[k]], lights)) : side;
    }
    for (u32 j = 0; j < ctx.chosen.size(); ++j) {
        side = point_slot_of[j] >= 0 ? std::max(side, local_resolution(*ctx.chosen[j].second, lights)) : side;
    }
    // Keep ordinary lights and their shadow assignments first. Both types of portal lamp use
    // spare spot entries, including when the light grid falls back to the fixed block.
    auto lamps =
        portal_lamps(scene, ctx.portal_sun, &ctx.frustums[0], ctx.baked != nullptr,
                     _lights_available && ctx.spots.size() < max_spot_lights ? max_spot_lights - ctx.spots.size() : 0);
    std::array<u32, max_spot_shadow_maps> portal_sizes{};
    // Keep ownership by source and link across changes in importance order. Each view has its
    // own set of candidates. Ordinary spots always get their physical slots first.
    auto& slots = ctx.view->_portal_lamp_slots;
    if (maps_possible && !lamps.empty() && asked && spot_cap) {
        std::array<u32, max_spot_shadow_maps> spare{};
        u32 count = 0;
        for (u32 slot = 0; slot < spot_cap; ++slot)
            if (std::ranges::find(spot_slot_of, i32(slot)) == spot_slot_of.end())
                spare[count++] = slot;
        slots.held.resize(count);
        slots.keep = 1;
        std::array<ShadowRequest3D, max_spot_lights> requests{};
        for (std::size_t k = 0; k < lamps.size(); ++k)
            if (lamps[k].image.shadow_enabled)
                requests[k] = {lamps[k].key, lamps[k].importance};
        std::vector<i32> assigned;
        assign_shadow_slots(slots, {requests.data(), lamps.size()}, shadow_hysteresis, assigned);
        for (std::size_t k = 0; k < lamps.size(); ++k) {
            if (assigned[k] < 0)
                continue;
            const u32 slot = spare[assigned[k]];
            lamps[k].slot = i32(slot);
            portal_sizes[slot] = local_resolution(lamps[k].image, lights);
            side = std::max(side, portal_sizes[slot]);
            any_spot_map = true;
        }
    } else {
        slots.held.clear();
    }
    if ((any_spot_map || any_point_map) && _local_map && side < _local_side) {
        if (++_local_smaller < _release_after)
            side = _local_side;
        else
            _local_smaller = 0;
    } else if (any_spot_map || any_point_map) {
        _local_smaller = 0;
    }
    // The maps: a spot's is the map of its slot, a point light's cube the six from max_spot_shadow_maps + 6 x its
    // slot; each placed in the array by pack_local_maps (the largest first, several to a layer when smaller than it).
    side = std::bit_ceil(std::clamp(side, 64u, 4096u));
    // Every held slot's maps, the chosen ones' at their lights' resolution, the others' (lights another view chose) at
    // the one they had: the same maps land in the same places whichever view draws.
    for (u32 k = 0; k < ctx.spots.size(); ++k)
        if (spot_slot_of[k] >= 0)
            _spot_slot_resolution[static_cast<u32>(spot_slot_of[k])] =
                local_resolution(lights.spots[ctx.spots[k]], lights);
    for (u32 j = 0; j < ctx.chosen.size(); ++j)
        if (point_slot_of[j] >= 0)
            _point_slot_resolution[static_cast<u32>(point_slot_of[j])] =
                local_resolution(*ctx.chosen[j].second, lights);
    std::vector<std::pair<u32, u32>> wanted_maps;
    for (u32 slot = 0; slot < _spot_slots.held.size() && slot < max_spot_shadow_maps; ++slot)
        if (portal_sizes[slot])
            wanted_maps.push_back({slot, local_map_size(portal_sizes[slot], side)});
        else if (_spot_slots.held[slot] != 0)
            wanted_maps.push_back({slot, local_map_size(_spot_slot_resolution[slot], side)});
    for (u32 slot = 0; slot < _point_slots.held.size() && slot < max_point_shadow_maps; ++slot)
        if (_point_slots.held[slot] != 0) {
            const u32 size = local_map_size(_point_slot_resolution[slot], side);
            for (u32 f = 0; f < cube_faces; ++f)
                wanted_maps.push_back({max_spot_shadow_maps + cube_faces * slot + f, size});
        }
    std::array<LocalPlace, max_local_shadow_layers> places{};
    const u32 layers = pack_local_maps(side, wanted_maps, places);
    if ((any_spot_map || any_point_map) && !ensure_local_map(side, layers)) {
        // Not made: no local shadows this render (the lights still light).
        std::fill(spot_slot_of.begin(), spot_slot_of.end(), -1);
        std::fill(point_slot_of.begin(), point_slot_of.end(), -1);
        for (auto& lamp : lamps)
            lamp.slot = -1;
        any_spot_map = any_point_map = false;
    }

    // The shader's block: the spots, and each layer's matrix and numbers.
    const f32 side_f = static_cast<f32>(std::max(_local_side, 1u));
    lu.local[0] = any_spot_map || any_point_map ? 1.0f / side_f : 0.0f;
    ctx.spot_layers.assign(ctx.spots.size(), -1.0f);
    for (u32 k = 0; k < ctx.spots.size(); ++k) {
        ctx.spot_layers[k] = static_cast<f32>(spot_slot_of[k]);
        if (k < max_spot_lights) {
            const SpotLightSource3D& l = lights.spots[ctx.spots[k]];
            const SpotCone3D cone = spot_cone(l);
            f32* o = lu.spots + 16 * k;
            put(o, l.position, l.radius);
            const f32 size = std::max(l.size, 0.01f);
            put_color(o + 4, l.color, size * size);
            put(o + 8, cone.axis, cone.cos_outer);
            put(o + 12, {cone.scale, static_cast<f32>(spot_slot_of[k]), 0.0f}, 0.0f);
        }
        if (ctx.spots[k] < RenderDebugStats3D::max_reported_lights) {
            stats.spot_slot[ctx.spots[k]] = spot_slot_of[k];
        }
    }
    for (u32 i = 0; i < max_lights; ++i) {
        lu.point_shadow[4 * i] = -1.0f;
    }
    ctx.point_layers.assign(ctx.chosen.size(), -1.0f);
    const auto set_layer = [&](u32 map, const LocalShadowView3D& v, u32 res, const auto& light, f32 radius) {
        const LocalPlace& at = places[map];
        put_local_map(lu, map, v, res, side_f, light.position, std::max(light.shadow_bias, 0.0f),
                      std::max(light.shadow_normal_offset, 0.0f), std::clamp(light.shadow_softness, 0.25f, 4.0f),
                      local_shadow_far(light.shadow_distance, radius), at.layer, at.x, at.y);
    };
    const auto make_view = [&](const LocalShadowView3D& v, u32 map, u32 res, u32 kind, u32 owner, Vec3f centre,
                               f32 radius, Vec3f eye, Vec3f axis) {
        LocalView view;
        view.eye = eye;
        view.axis = axis;
        view.near_plane = v.near_plane;
        view.per_unit = 0.5f * static_cast<f32>(res) / std::max(v.tan_half, 1e-3f);
        view.view_projection = v.view_projection;
        view.frustum = frustum_of(v.view_projection);
        view.texture = _local_map.handle();
        view.layer = places[map].layer;
        view.x = places[map].x;
        view.y = places[map].y;
        // (A map that fills its layer clears it whole on load, as before packing: no load of the layer, no clearing
        // draw, which a tiled GPU pays for.)
        view.packed = places[map].x != 0 || places[map].y != 0 || res < _local_side;
        view.cache = map;
        view.size = res;
        view.kind = kind;
        view.owner = owner;
        view.centre = centre;
        view.radius = radius;
        view.bounded = true;
        return view;
    };
    for (u32 k = 0; k < ctx.spots.size(); ++k) {
        if (spot_slot_of[k] < 0) {
            continue;
        }
        const SpotLightSource3D& l = lights.spots[ctx.spots[k]];
        const u32 layer = static_cast<u32>(spot_slot_of[k]); // (its map)
        const u32 res = places[layer].size;
        const LocalShadowView3D v = spot_shadow_view(l, res);
        Vec3f c;
        f32 r;
        spot_bounding_sphere(l, c, r);
        set_layer(layer, v, res, l, l.radius);
        _local_views.push_back(make_view(v, layer, res, 0, ctx.spots[k], c, r, l.position, kin::spot_cone(l).axis));
    }
    for (u32 j = 0; j < ctx.chosen.size(); ++j) {
        if (point_slot_of[j] < 0) {
            continue;
        }
        const PointLightSource3D& l = *ctx.chosen[j].second;
        const u32 index = static_cast<u32>(&l - lights.points.data());
        const u32 base = max_spot_shadow_maps + cube_faces * static_cast<u32>(point_slot_of[j]);
        const u32 res = places[base].size;
        ctx.point_layers[j] = static_cast<f32>(base);
        if (j < max_lights) {
            lu.point_shadow[4 * j] = static_cast<f32>(base);
        }
        if (index < RenderDebugStats3D::max_reported_lights) {
            stats.point_slot[index] = point_slot_of[j];
        }
        static const Vec3f axes[6] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
        for (u32 f = 0; f < cube_faces; ++f) {
            const LocalShadowView3D v = cube_face_view(l, f, res);
            set_layer(base + f, v, res, l, l.radius);
            auto view = make_view(v, base + f, res, 1, index, l.position, l.radius, l.position, axes[f]);
            const Vec3f up = std::abs(axes[f].y) > 0.99f ? Vec3f{0.0f, 0.0f, -1.0f} : Vec3f{0.0f, 1.0f, 0.0f};
            // A face no visible surface can fall in is not drawn.
            view.wanted =
                !ctx.scene.cull || pyramid_in(ctx.frustums[0], l.position, axes[f], up, v.tan_half, v.far_plane);
            _local_views.push_back(std::move(view));
        }
    }

    lu.local[1] = f32(lamps.size());
    for (std::size_t k = 0; k < lamps.size(); ++k) {
        const auto& lamp = lamps[k];
        const auto& l = lamp.image;
        const GridLight g = lamp.packed();
        std::memcpy(lu.spots + 16 * (ctx.spots.size() + k), &g, sizeof(g));
        ctx.portal_volumetric[k] = l.volumetric;
        ctx.portal_lamp_keys[k] = lamp.key;
        if (lamp.slot < 0)
            continue;
        // The lamp may be the only map in this view. The two clipped phases are recorded with
        // the portal sunlight after the ordinary local views, using the same atlas and sampler.
        ctx.local_depth = &_local_map;
        const u32 map = u32(lamp.slot), res = places[map].size;
        auto v = portal_lamp_view(lamp, ctx.portal_sun, res);
        set_layer(map, v, res, l, l.radius);
        // Pushing a receiver along its normal by a long-axis texel can leave a narrow map.
        const auto& opening = ctx.portal_sun.lights[lamp.link];
        const f32 x = opening.direction[3], y = opening.aperture[0];
        lu.local_b[4 * map + 1] *= std::min(x, y) / std::max(x, y);
        const auto& [entry, exit] = ctx.portal_sun.links[lamp.link];
        const Vec3f normal = entry.rotation.rotate({0, 0, 1});
        auto receiver = make_view(v, map, res, 0, lamp.link, l.position, l.radius, l.position, normal);
        receiver.clip = plane_through(entry.position, normal);
        receiver.clip.w -= .005f;
        receiver.cache = portal_lamp_cache + 2 * map;
        ctx.portal_lamp_views.push_back(receiver);
        const Mat4f through = Mat4f::translation(entry.position) * Mat4f::rotation(portal_rotation(exit, entry)) *
                              Mat4f::translation(-exit.position);
        v.view_projection = v.view_projection * through;
        const Vec3f eye = portal_point(entry, exit, l.position);
        auto source = make_view(v, map, res, 0, lamp.link, eye, l.radius, eye, exit.rotation.rotate({0, 0, -1}));
        source.clip = ctx.portal_sun.source_clip[lamp.link];
        source.clip.w -= .005f;
        source.cache = receiver.cache + 1;
        source.append_depth = true;
        ctx.portal_lamp_views.push_back(source);
    }

    // The fill light's cascades (the moon).
    if (maps_possible && moon_asked && lights.shadow_area.size().x > 0 && lights.shadow_area.size().z > 0 &&
        lights.shadow_area.size().y >= 0) {
        const DirectionalShadow3D& fs = lights.fill_shadow;
        const u32 res = std::clamp(fs.resolution != 0 ? fs.resolution : lights.shadow_resolution, 64u, 8192u);
        const u32 wanted = std::clamp(fs.cascades, 1u, max_shadow_cascades);
        const u32 got = ensure_moon_map(res, wanted);
        if (got > 0) {
            const Vec3f to_moon = normalize(lights.fill.direction);
            const f32 distance = fs.distance > 0.0f ? fs.distance : lights.shadow_distance;
            ShadowCascades3D plan;
            std::array<GpuFrustum, max_shadow_cascades> slices{};
            if (std::min(wanted, got) > 1) {
                plan = fit_shadow_cascades(scene.camera, ctx.aspect, to_moon, lights.shadow_area, std::min(wanted, got),
                                           distance, _moon_side);
                for (u32 k = 0; k < plan.count; ++k) {
                    const ShadowCascade3D& c = plan.cascade[k];
                    slices[k] =
                        frustum_of(slice_of(scene.camera, c.slice_near, c.slice_far).view_projection(ctx.aspect));
                }
            } else {
                const SunBox3D box = fit_sun_box(lights.shadow_area, to_moon);
                plan.count = 1;
                plan.cascade[0].view_projection =
                    Mat4f::orthographic(box.lo.x, box.hi.x, box.lo.y, box.hi.y, box.z_near, box.z_far) * box.light_view;
                plan.cascade[0].texel_world =
                    std::max(box.hi.x - box.lo.x, box.hi.y - box.lo.y) / static_cast<f32>(_moon_side);
                plan.cascade[0].depth_range = std::max(box.z_far - box.z_near, 0.01f);
            }
            ctx.moon_plan = plan;
            ctx.moon_cascades = plan.count;
            lu.counts[1] = static_cast<f32>(plan.count);
            lu.counts[2] = std::clamp(fs.strength, 0.0f, 1.0f);
            lu.moon[0] = 1.0f / static_cast<f32>(_moon_side);
            for (u32 k = 0; k < plan.count; ++k) {
                const ShadowCascade3D& c = plan.cascade[k];
                std::memcpy(lu.moon_matrix + 16 * k, c.view_projection.m, 16 * sizeof(f32));
                lu.moon_bias[4 * k] = c.texel_world / c.depth_range;
                lu.moon_bias[4 * k + 1] = c.texel_world * 1.5f;
                lu.moon_end[k] = c.slice_far;
                lu.moon_blend[k] = c.blend_from;
                LocalView view;
                view.view_projection = c.view_projection;
                view.frustum = frustum_of(c.view_projection);
                view.slice = slices[k];
                view.texture = _moon_map.handle();
                view.layer = k;
                view.cache = max_local_shadow_layers + k;
                view.size = _moon_side;
                view.moon = true;
                view.single_map = plan.count == 1;
                view.down = to_moon * -1.0f;
                view.axis = view.down;
                view.eye = scene.camera.position;
                view.per_unit = 1.0f / std::max(c.texel_world, 1e-6f); // orthographic: pixels a world unit spans
                view.kind = 2;
                _local_views.push_back(std::move(view));
            }
        }
    }
    stats.moon_cascades = ctx.moon_cascades;

    // The GI's sun map: the sun's view over the GI's whole area (not only what the camera sees: the GI's voxels are
    // all round it), drawn and kept as the moon's, for the GI's light to read its voxels' sunlight by (gi_light.comp);
    // the voxels' own march, which their conservative cover makes close narrow gaps, is left for what it misses.
    _gi_sun_on = false;
    const GlobalIllumination3D& gi = scene.global_illumination;
    const Bounds3D& gi_area = gi.area;
    bool voxel_lighting = true;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    voxel_lighting = !ctx.view->_gi.ray_selected || scene.debug.gi_view == GiView3D::Radiance;
#endif
    if (voxel_lighting && maps_possible && scene.debug.gi_sun_map && gi.enabled && gi.probes.enabled && _gi_available &&
        ctx.sun_shines && lights.sun_shadow_strength > 0.0f && length_squared(lights.sun.direction) > 0.0f &&
        gi_area.size().x > 0 && gi_area.size().y > 0 && gi_area.size().z > 0 && ensure_gi_sun_map()) {
        const Vec3f to_sun = normalize(lights.sun.direction);
        const SunBox3D box = fit_sun_box(gi_area, to_sun);
        const Mat4f vp =
            Mat4f::orthographic(box.lo.x, box.hi.x, box.lo.y, box.hi.y, box.z_near, box.z_far) * box.light_view;
        const f32 texel = std::max(box.hi.x - box.lo.x, box.hi.y - box.lo.y) / static_cast<f32>(_gi_sun_side);
        _gi_sun_matrix = vp;
        _gi_sun_texel = texel;
        _gi_sun_bias = 2.0f * texel / std::max(box.z_far - box.z_near, 0.01f);
        _gi_sun_on = true;
        LocalView view;
        view.view_projection = vp;
        view.frustum = frustum_of(vp);
        view.texture = _gi_sun_map.handle();
        view.layer = 0;
        view.cache = gi_sun_cache;
        view.size = _gi_sun_side;
        view.gi_sun = true;
        view.single_map = true;
        view.down = to_sun * -1.0f;
        view.axis = view.down;
        view.eye = scene.camera.position;
        view.per_unit = 1.0f / std::max(texel, 1e-6f);
        view.kind = 2;
        _local_views.push_back(std::move(view));
    }
    stats.gi_sun_map = _gi_sun_on;
    lu.counts[0] = static_cast<f32>(std::min<std::size_t>(ctx.spots.size(), max_spot_lights));
    lu.counts[3] = std::clamp(lights.sun_shadow_strength, 0.0f, 1.0f);
    // (More point lights than the plain shaders loop over: the grid's, in the light variants, draws them all.)
    ctx.lights_variant = _lights_available && (!ctx.spots.empty() || !lamps.empty() || any_spot_map || any_point_map ||
                                               ctx.moon_cascades > 0 || sun_filter || ctx.chosen.size() > max_lights);

    // Idle arrays go back after a while, as the view's targets do.
    const bool local_used = any_spot_map || any_point_map;
    if (local_used) {
        _local_idle = 0;
    } else if (_local_map && ++_local_idle >= _release_after) {
        _local_map = {};
        _local_side = _local_layers = 0;
        ++_local_generation;
        _local_idle = 0;
    }
    if (ctx.moon_cascades > 0) {
        _moon_idle = 0;
    } else if (_moon_map && ++_moon_idle >= _release_after) {
        _moon_map = {};
        _moon_side = _moon_layers = 0;
        ++_moon_generation;
        _moon_idle = 0;
    }
    const u32 texel_bytes = _shadow_format == SDL_GPU_TEXTUREFORMAT_D16_UNORM ? 2u : 4u;
    stats.local_shadow_bytes = static_cast<u64>(_local_side) * _local_side * _local_layers * texel_bytes +
                               static_cast<u64>(_moon_side) * _moon_side * _moon_layers * texel_bytes;
}

void GpuRenderer3D::build_light_grid(FrameCtx& ctx) {
    ctx.grid_cells = 0;
    if (!_lights_available) {
        return;
    }
    const Scene3D& scene = ctx.scene;
    const Lights3D& lights = scene.lights;
    // The lights: the points, then the spots, as the fixed blocks have them (a cell's list in that order adds up their
    // light as the fixed loops do), each with its bounding sphere.
    auto& list = _grid_light_scratch;
    auto& spheres = _grid_sphere_scratch;
    list.clear();
    spheres.clear();
    if (ctx.grid_possible) {
        list.reserve(ctx.chosen.size() + ctx.spots.size() + u32(ctx.lu.local[1]));
        spheres.reserve(list.capacity());
        for (std::size_t j = 0; j < ctx.chosen.size(); ++j) {
            const PointLightSource3D& l = *ctx.chosen[j].second;
            list.push_back(grid_light(l, ctx.point_layers[j]));
            spheres.push_back({l.position, l.radius});
        }
        for (std::size_t k = 0; k < ctx.spots.size(); ++k) {
            const SpotLightSource3D& l = lights.spots[ctx.spots[k]];
            list.push_back(grid_light(l, ctx.spot_layers[k]));
            Vec3f c;
            f32 r;
            spot_bounding_sphere(l, c, r);
            spheres.push_back({c, r});
        }
        for (u32 i = 0; i < u32(ctx.lu.local[1]); ++i) {
            const GridLight g = ctx.lu.portal_lamp(i);
            list.push_back(g);
            spheres.push_back({{g.at[0], g.at[1], g.at[2]}, g.at[3]});
        }
    }

    // The cells: tiles of the view by slices of the depth along the camera's forward (as the fragment measures it),
    // the last slice ending where the farthest light's reach does. A light's cells are those of the box round its
    // sphere: the tiles it shows in (sphere_extent, with the jittered matrix the pass draws with, a pixel more each
    // way) by the slices its depth spans. The lists are filled in the lights'
    // order.
    const Vec2i size = ctx.view->extent();
    const u32 across = (static_cast<u32>(std::max(size.x, 1)) + grid_tile - 1) / grid_tile;
    const u32 down = (static_cast<u32>(std::max(size.y, 1)) + grid_tile - 1) / grid_tile;
    const u32 cells = across * down * grid_slices;
    const Vec3f eye = scene.camera.position, forward = scene.camera.forward();
    f32 far = 2.0f * grid_near;
    for (const auto& [c, r] : spheres) {
        far = std::max(far, dot(c - eye, forward) + r);
    }
    const f32 scale = static_cast<f32>(grid_slices) / std::log(far / grid_near);
    const auto slice = [&](f32 depth) {
        const f32 x = std::log(std::max(depth, grid_near) / grid_near) * scale;
        return std::min(static_cast<u32>(std::max(x, 0.0f)), grid_slices - 1);
    };
    auto& boxes = _grid_box_scratch;
    boxes.assign(list.size(), {}); // empty: x0 > x1
    const Mat4f& vp = ctx.drawn[0];
    const auto row_of = [&](int r) { return Vec4f{vp.at(r, 0), vp.at(r, 1), vp.at(r, 2), vp.at(r, 3)}; };
    const Vec4f row_x = row_of(0), row_y = row_of(1), row_w = row_of(3);
    // (A perspective's w is the depth; an orthographic one's 1 everywhere.)
    const f32 near_w =
        scene.camera.projection == Projection3D::Perspective ? std::max(scene.camera.z_near * 0.5f, 1e-4f) : 1e-4f;
    for (std::size_t i = 0; i < spheres.size(); ++i) {
        const auto& [c, r] = spheres[i];
        const f32 depth = dot(c - eye, forward);
        if (depth + r <= 0.0f) {
            continue;
        }
        f32 px0 = 0.0f, px1 = static_cast<f32>(size.x), py0 = 0.0f, py1 = static_cast<f32>(size.y);
        f32 x_lo, x_hi, y_lo, y_hi;
        if (!sphere_extent(row_x, row_w, c, r, near_w, x_lo, x_hi) ||
            !sphere_extent(row_y, row_w, c, r, near_w, y_lo, y_hi))
            continue; // behind the near plane
        // SDL_GPU's clip space has +Y up; the window's pixels, as gl_FragCoord, count down from the top.
        px0 = std::max(px0, (x_lo * 0.5f + 0.5f) * px1 - 1.0f);
        const f32 right = (x_hi * 0.5f + 0.5f) * static_cast<f32>(size.x) + 1.0f;
        py0 = std::max(py0, (0.5f - y_hi * 0.5f) * py1 - 1.0f);
        const f32 bottom = (0.5f - y_lo * 0.5f) * static_cast<f32>(size.y) + 1.0f;
        px1 = std::min(px1, right);
        py1 = std::min(py1, bottom);
        if (px0 >= px1 || py0 >= py1) {
            continue; // beside the view
        }
        const auto tile = [](f32 p, u32 n) { return std::min(static_cast<u32>(std::max(p, 0.0f)) / grid_tile, n - 1); };
        boxes[i] = {tile(px0, across), tile(px1, across), tile(py0, down),
                    tile(py1, down),   slice(depth - r),  slice(depth + r)};
    }
    // A projected box is the Cartesian product of three intervals. Axis
    // membership masks recover each cell's exact light set; emit its ordered
    // IDs directly, without counting and then scattering over every box.
    const bool fits = _grid_lists.build(boxes, across, down, grid_slices);
    if (!fits)
        warn_once(_grid_warned, "3D: the light grid's lists overflowed: the 16 strongest of each kind light the view");
    if (fits && !list.empty()) {
        ctx.grid_tiles = {across, down, grid_slices};
        ctx.grid_cells = cells;
        ctx.grid_scale = scale;
        ctx.stats.light_grid_entries = static_cast<u32>(_grid_lists.data.size()) - cells;
    } else {
        list.assign(1, GridLight{});
    }
    const auto& data = _grid_lists.data;
    // The light variants read both whether the grid lights the pass or not (bound with their samplers).
    const u32 light_bytes = static_cast<u32>(list.size() * sizeof(GridLight));
    ensure_buffer(_grid_lights, light_bytes, 64 * sizeof(GridLight), SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ);
    _device->upload_storage_buffer(_grid_lights->handle(), 0, light_bytes, list.data(), /*cycle=*/true);
    const u32 cell_bytes = static_cast<u32>(data.size() * sizeof(u32));
    ensure_buffer(_grid_cells, cell_bytes, 64 * 1024, SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ);
    _device->upload_storage_buffer(_grid_cells->handle(), 0, cell_bytes, data.data(), /*cycle=*/true);
}

// The light variants' block for scene `s`, into `slot`. The overlay's lights are carried into its space and have no
// shadows.
void GpuRenderer3D::push_local_lights(const FrameCtx& ctx, u32 s, u32 slot) {
    LocalLightUniforms u = ctx.lu;
    if (s != 0) {
        u.local[1] = 0; // the overlay is in camera space, without the world's openings
        const Mat4f to_space = ctx.scenes[1]->camera.view().inverse() * ctx.scene.camera.view();
        for (u32 k = 0; k < static_cast<u32>(u.counts[0]); ++k) {
            f32* o = u.spots + 16 * k;
            const Vec3f position = to_space.apply({o[0], o[1], o[2]});
            const Vec3f axis = normalize(to_space.apply_vector({o[8], o[9], o[10]}));
            put(o, position, o[3]);
            put(o + 8, axis, o[11]);
            o[13] = -1.0f;
        }
        for (u32 i = 0; i < max_lights; ++i) {
            u.point_shadow[4 * i] = -1.0f;
        }
        u.counts[1] = 0.0f;
    }
    SDL_PushGPUFragmentUniformData(ctx.commands, slot, &u, sizeof(u));
}

GpuRenderer3D::BakedVariant GpuRenderer3D::baked_variant(const FrameCtx& ctx, const DrawRef& ref) const {
    if (!ctx.baked || !ctx.lights_variant)
        return BakedVariant::Off;
    return baked_variant(ref, ctx.main_velocity);
}

// Warm-up already knows whether the draw uses lighting and the scene has a bake.
GpuRenderer3D::BakedVariant GpuRenderer3D::baked_variant(const DrawRef& ref, bool velocity) const {
    if (ref.scene != 0)
        return BakedVariant::Off;
    const Material3D& m = ref.draw->material;
    if (m.unlit || m.wireframe)
        return BakedVariant::Off;
    // A custom shader reads the bake where it was made to (KIN_BAKED_LIGHT): the plain vertex shaders, never the
    // velocity ones (a custom shader writes no velocity).
    if (m.shader.backend()) {
        const auto* custom = dynamic_cast<const GpuMaterialShader3D*>(m.shader.backend().get());
        if (!custom || !custom->baked || !_no_baked_lighting)
            return BakedVariant::Off;
        const GpuShader& vertex = ref.retained != ~0u ? _lightmap_indexed_vertex : _lightmap_vertex;
        return ref.mesh->lightmap_uv && !ref.skinned && vertex ? BakedVariant::Lightmap : BakedVariant::Probes;
    }
    if (!_baked_fragments[2 * u32(velocity)])
        return BakedVariant::Off;
    // A surface shader reads the bake with its own baked variants (a surface made without them: not at all).
    const auto* surface = dynamic_cast<const GpuSurfaceShader3D*>(m.surface.backend().get());
    if (m.surface.backend() && (!surface || !surface->bakes(velocity))) {
        if (surface && !surface->warned_bake) {
            surface->warned_bake = true;
            KIN_LOG_WARN("render", "3D: a material graph drawn with baked lighting has no baked lighting variants: lit "
                                   "as without the bake (cook it for baked lighting: kin_material_graph cook "
                                   "--baked-lighting, or BAKED_LIGHTING)");
        }
        return BakedVariant::Off;
    }
    if (surface && surface->offsets())
        return BakedVariant::Probes;
    if (ref.mesh->lightmap_uv && !ref.skinned) {
        const GpuShader& vertex = velocity              ? _velocity_lightmap_vertex
                                  : ref.retained != ~0u ? _lightmap_indexed_vertex
                                                        : _lightmap_vertex;
        if (vertex)
            return BakedVariant::Lightmap;
    }
    return BakedVariant::Probes;
}

bool GpuRenderer3D::gi_unread(const Scene3D& scene) const {
    if (!baked_lighting(scene) || !_baked_fragments[0] || !_baked_fragments[2] ||
        scene.debug.gi_view != RenderDebugOptions3D{}.gi_view)
        return false;
    const auto reads_gi = [](const Scene3D::Draw& draw) {
        const Material3D& m = draw.material;
        if (m.unlit || m.wireframe || m.shader.backend() || !m.surface.backend())
            return false; // (no light, a custom shader, or the stock shaders' baked variants)
        const auto* surface = dynamic_cast<const GpuSurfaceShader3D*>(m.surface.backend().get());
        return surface && !(surface->bakes(false) && surface->bakes(true));
    };
    return std::ranges::none_of(scene.draws(), reads_gi);
}

const GpuBakedLighting3D* GpuRenderer3D::baked_lighting(const Scene3D& scene) const {
    if (!_baked_available || !_lights_available || !scene.baked_lighting)
        return nullptr;
    return dynamic_cast<const GpuBakedLighting3D*>(scene.baked_lighting.backend().get());
}

void GpuRenderer3D::choose_point_lights(FrameCtx& ctx) {
    const Scene3D& scene = ctx.scene;
    const Lights3D& lights = scene.lights;
    RenderDebugStats3D& stats = ctx.stats;
    // Point lights: those reaching the view, strongest and nearest first (not those baked, with baked lighting).
    for (const PointLightSource3D& light : lights.points) {
        if (light.radius <= 0 || !sphere_in(ctx.frustums[0], light.position, light.radius) ||
            (ctx.baked && light.bake == LightBake3D::Baked)) {
            continue;
        }
        // What it adds a unit from the camera's nearest surface it reaches:
        // its intensity over the square of the distance, at least a unit.
        const f32 strength = std::max({light.color.r, light.color.g, light.color.b});
        const f32 distance = std::max(1.0f, length(light.position - scene.camera.position) - light.radius);
        ctx.chosen.push_back({strength / (distance * distance), &light});
    }
    std::sort(ctx.chosen.begin(), ctx.chosen.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    ctx.grid_possible = _lights_available && scene.debug.light_grid;
    ctx.chosen.resize(std::min<std::size_t>(ctx.chosen.size(), ctx.grid_possible ? max_grid_lights : max_lights));
    stats.lights = static_cast<u32>(ctx.chosen.size());
}

// The frame's uniforms, the scene's (s = 0) and the overlay's (1). The overlay's space is its
// camera's: the scene's lights are carried into it (seen from where the scene's camera is),
// without shadows.
void GpuRenderer3D::push_frame_uniforms(FrameCtx& ctx, u32 s, u32 slot, bool record_history) {
    const Scene3D& scene = ctx.scene;
    const Lights3D& lights = scene.lights;
    const GpuView3D* view = ctx.view;
    // A temporally anti-aliased picture is drawn in linear light into float and encoded after the resolve.
    // (Not the subsurface pass's float target.)
    const bool encode =
        !ctx.taa && view->_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM && ctx.subsurface_mode != 2; // a gamma target
    const bool decode =
        _owner->_color_texture_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM; // textures stored encoded
    FrameUniforms f{};
    f.subsurface[0] = s == 0 ? static_cast<f32>(ctx.subsurface_mode) : 0.0f; // (the overlay is not scattered)
    if (s == 0) {
        f.portal_sun[0] = f32(ctx.portal_sun.count);
        f.portal_sun[1] = ctx.sun_size ? 1.0f / f32(ctx.sun_size) : 0;
        f.portal_sun[2] = std::clamp(lights.sun_shadow_strength, 0.0f, 1.0f);
        f.portal_sun[3] = f32(ctx.portal_sun.chains);
        std::copy_n(ctx.portal_sun.lights.data(), ctx.portal_sun.chains ? max_portal_sun_maps : ctx.portal_sun.count,
                    f.portal);
    }
    const Mat4f to_space = s == 0 ? Mat4f{} : ctx.scenes[1]->camera.view().inverse() * scene.camera.view();
    // The sun's disc: the sky's where it draws one, else the real sun's (0.53 degrees across).
    const f32 sun_degrees = scene.sky.enabled ? std::clamp(scene.sky.sun_size, 0.0f, 20.0f) : 0.53f;
    put(f.sun_direction, normalize(to_space.apply_vector(normalize(lights.sun.direction))),
        0.5f * sun_degrees * (3.14159265f / 180.0f));
    // (w: 1 when the sun's light is baked, LightBake3D::Baked: surfaces take it from the bake, the sky keeps it.)
    const bool sun_baked = s == 0 && ctx.baked && lights.sun.bake == LightBake3D::Baked; // (the overlay's own lights)
    put_color(f.sun_color, lights.sun.color, sun_baked ? 1.0f : 0.0f);
    if (s == 0 && ctx.baked && ctx.baked->probe_depth > 0) {
        const Bounds3D& area = ctx.baked->probe_area;
        put(f.baked, area.min, 1.0f);
        put(f.baked + 4, area.max - area.min, static_cast<f32>(ctx.baked->probe_depth));
    }
    put_color(f.ambient, lights.ambient, 0.0f);
    put_color(f.ground_ambient, (lights.ground_ambient.enabled ? lights.ground_ambient.color : lights.ambient), 0.0f);
    const bool fill = length_squared(lights.fill.direction) > 0;
    put(f.fill_direction, fill ? normalize(to_space.apply_vector(normalize(lights.fill.direction))) : Vec3f{}, 0.0f);
    put_color(f.fill_color,
              fill && !(s == 0 && ctx.baked && lights.fill.bake == LightBake3D::Baked) ? lights.fill.color
                                                                                       : LinearRgb{},
              0.0f);
    const bool lit_by_sun_shadow = ctx.shadows && s == 0;
    const std::size_t points = std::min<std::size_t>(ctx.chosen.size(), max_lights);
    put(f.flags,
        {output_flag(encode, view->_options.compress && !view->_hdr), decode ? 1.0f : 0.0f,
         lit_by_sun_shadow ? 1.0f : 0.0f},
        static_cast<f32>(points));
    // The light grid lights the scene's own pass (the overlay's lights are carried into its space: its fixed blocks).
    if (s == 0 && ctx.grid_cells > 0) {
        put(f.grid, {1.0f, static_cast<f32>(grid_tile), grid_near}, ctx.grid_scale);
        put(f.grid_size,
            {static_cast<f32>(ctx.grid_tiles[0]), static_cast<f32>(ctx.grid_tiles[1]),
             static_cast<f32>(ctx.grid_tiles[2])},
            static_cast<f32>(ctx.grid_cells));
    }
    put(f.eye, ctx.scenes[s]->camera.position, 1.0f);
    f.time[0] = ctx.scenes[s]->time;
    f.time[1] = ctx.scene.specular_multiscatter ? 0.0f : 1.0f; // (0, the block's zero, is kin's own: on)
    f.time[2] = static_cast<f32>(static_cast<u32>(ctx.scene.debug.surface_channel)); // (a bake's: kin_mesh_main)
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    // Only the private stand-in draws have spare alpha. Snapshot and debug channels retain coverage.
    if (ctx.surface_only && std::ranges::any_of(_gi_proxy_targets, [&](const ProxyTargets& targets) {
            return targets.depth && ctx.surface_depth == &gpu_texture(targets.depth)->texture();
        }))
        f.time[3] = 1.f;
#endif
    if (ctx.environment) {
        // The picture turned by the light's rotation; in the overlay's space the
        // directions come back to the scene's first.
        const Mat4f to_environment = Mat4f::rotation_y(ctx.sky_env_used ? 0.0f : -lights.environment_rotation) *
                                     (s == 0 ? Mat4f{} : to_space.inverse());
        put(f.environment, {lights.environment_intensity, static_cast<f32>(ctx.environment->levels - 1), 0.0f}, 1.0f);
        std::memcpy(f.environment_matrix, to_environment.m, sizeof(f.environment_matrix));
    }
    f.environment[2] = std::clamp(ctx.scene.specular_aa, 0.0f, 1.0f); // the overlay's too, as anisotropy
    // Receiver bias in each cascade's own texels; the shader optionally
    // corrects each PCF tap for the geometric receiver plane.
    const f32 slope = lit_by_sun_shadow && lights.sun_shadow_angle > 0.0f
                          ? std::tan(std::min(lights.sun_shadow_angle, 5.0f) * (3.14159265f / 360.0f))
                          : 0.0f;
    put(f.shadow,
        {static_cast<f32>(std::max(ctx.cascades, 1u)), lights.shadow_receiver_plane_bias ? 1.0f : 0.0f,
         ctx.sun_size > 0 ? 1.0f / static_cast<f32>(ctx.sun_size) : 0.0f},
        slope);
    put(f.cascade_forward, scene.camera.forward(), 0.0f);
    // The overlay is not occluded: it is not in the pre-pass (the world's
    // occlusion would darken a gun by what is behind it, not by its own creases).
    put(f.occlusion,
        {ctx.occluded && s == 0 ? 1.0f : 0.0f, (ctx.contacted || ctx.cloud_shadowed) && s == 0 ? 1.0f : 0.0f,
         1.0f / static_cast<f32>(view->_size.x)},
        1.0f / static_cast<f32>(view->_size.y));
    if (ctx.cascades > 1) {
        for (u32 k = 0; k < ctx.cascades; ++k) {
            const ShadowCascade3D& c = ctx.plan.cascade[k];
            std::memcpy(f.shadow_matrix + 16 * k, c.view_projection.m, 16 * sizeof(f32));
            f.cascade_bias[4 * k] = std::max(lights.shadow_bias, 0.0f) * c.texel_world / c.depth_range;
            f.cascade_bias[4 * k + 1] = std::max(lights.shadow_normal_offset, 0.0f) * c.texel_world;
            f.cascade_end[k] = c.slice_far;
            f.cascade_blend[k] = c.blend_from;
        }
    } else {
        std::memcpy(f.shadow_matrix, ctx.light_vp.m, 16 * sizeof(f32));
        f.cascade_bias[0] = std::max(lights.shadow_bias, 0.0f) * ctx.texel_world / ctx.depth_range;
        f.cascade_bias[1] = std::max(lights.shadow_normal_offset, 0.0f) * ctx.texel_world;
    }
    if (slope > 0) {
        // A unit of reverse depth spans depth_range world units along the light.
        // The orthographic rows convert a world radius to NDC on each axis.
        for (u32 k = 0; k < ctx.cascades; ++k) {
            const f32 range = ctx.cascades > 1 ? ctx.plan.cascade[k].depth_range : ctx.depth_range;
            const f32 scale = 0.5f * static_cast<f32>(ctx.sun_size) * range * slope;
            for (u32 axis = 0; axis < 2; ++axis) {
                const f32* row = f.shadow_matrix + 16 * k + axis;
                f.cascade_bias[4 * k + 2 + axis] = scale * length(Vec3f{row[0], row[4], row[8]});
            }
        }
    }
    for (std::size_t i = 0; i < points; ++i) {
        put(f.lights + i * 8, to_space.apply(ctx.chosen[i].second->position), ctx.chosen[i].second->radius);
        const f32 size = std::max(ctx.chosen[i].second->size, 0.01f);
        put_color(f.lights + i * 8 + 4, ctx.chosen[i].second->color, size * size);
    }
    // Screen-space reflections, the scene's own pass only (ssr_trace).
    if (s == 0 && ctx.ssr) {
        f.ssr[0] = 1.0f;
        const SsrLayout layout = ssr_layout(view->_size, view->extent());
        f.ssr[1] = static_cast<f32>(layout.w);
        f.ssr[2] = static_cast<f32>(layout.h);
        f.ssr[3] = std::clamp(ctx.scene.ssr.max_roughness, 0.0f, 1.0f);
        // The pyramid as the frame before kept it: its levels and its grid (x + 4096 y).
        f.ssr_pyramid[0] = static_cast<f32>(view->_ssr_prior_levels);
        f.ssr_pyramid[1] = view->_ssr_prior_y;
        f.ssr_pyramid[2] = static_cast<f32>(layout.pyramid_word);
        f.ssr_pyramid[3] = static_cast<f32>(view->_ssr_prior_grid.x + 4096 * view->_ssr_prior_grid.y);
        std::memcpy(f.ssr_previous, view->_ssr_prior.m, sizeof(f.ssr_previous));
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
        if (ctx.stats.ray_reflections_active) {
            // The pyramid now contains current hit radiance. Its grid always follows this view.
            f.ssr[0] = 2.0f + std::clamp(ctx.scene.ssr.intensity, 0.f, 1.f);
            // Negative selects the four-word temporal result in place of the three-word mirror trace.
            f.ssr_pyramid[0] = ctx.stats.ray_glossy_active ? -1.f : ctx.reflection_filtered ? f32(layout.levels) : 0.f;
            f.ssr_pyramid[1] = ctx.main_projection.at(1, 1);
            f.ssr_pyramid[3] = 0.f;
        }
#endif
    }
    // The reflection probes too (prepare_reflections).
    if (s == 0 && ctx.probe_count > 0) {
        // Preserve the camera's probe list even if offscreen boxes rank higher at a ray hit.
        u32 visible = 0;
        for (u32 i = 0; i < ctx.probe_count; ++i) {
            if (!(ctx.offscreen_probes & (1u << i))) {
                std::memcpy(f.probe + visible * 24, ctx.probe_records.data() + i * 24, 24 * sizeof(f32));
                ++visible;
            }
        }
        f.probes[0] = static_cast<f32>(visible);
        f.probes[1] = static_cast<f32>(_reflection_levels - 1);
    }
    // The probes are in the scene's world: the overlay keeps the sky's light.
    if (ctx.gi_resolved && s == 0) {
        f.gi[0] = 1.0f;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
        if (ctx.view->_gi.near_lit)
            f.gi[0] = 2.0f;
#endif
        f.gi[1] = ctx.view->_gi.area_resolved ? 1.0f : 0.0f;
        f.gi[2] = ctx.view->_gi.area_resolved ? static_cast<f32>(ctx.view->_gi.area_emitter_count) : 0.0f;
        f.gi[3] = ctx.scene.global_illumination.probes.intensity;
    }

    SDL_PushGPUFragmentUniformData(ctx.commands, slot, &f, sizeof(f));
}

void GpuRenderer3D::screen_space(FrameCtx& ctx) {
    if (!ctx.geometry_ready)
        return;
    auto* view = ctx.view;
    auto& stats = ctx.stats;
    auto* commands = ctx.commands;
    const auto& scene = ctx.scene;
    const auto& ao = scene.ambient_occlusion;
    const auto& contact = scene.contact_shadows;
    const auto& lights = scene.lights;
    const bool want_contact = ctx.contact_wanted;
    // The short-range AO horizons can now account for directions already shaded by the GI surface pass.
    ctx.gi_resolved = ctx.gi_lit && gi_resolve(commands, *view, _gi_borrowed, scene, ctx.main_projection,
                                               ctx.temporal && !ctx.taa_reset, stats);
    // Both of them, at one size (the occlusion not at half): one blur serves both.
    const bool merge = ctx.ao_wanted && want_contact && _ao_blur_both_pipeline &&
                       view->_ao_raw.width() == view->_contact_raw.width() &&
                       view->_ao_raw.height() == view->_contact_raw.height();
    _chain_ready = false;
    if (ctx.ao_wanted) {
        f32 detail_reach = ao.radius;
        if (ctx.gi_lit) {
            const auto& gi = (_gi_borrowed ? _gi_borrowed : view)->_gi;
            // GI samples 0.3 spacings out from the receiver. Keep full-weight AO for geometry beneath that
            // offset (at least a finest voxel); select it per surface using resolved GI coverage.
            detail_reach = std::max(gi.cell, gi_normal_bias * gi.cell * static_cast<f32>(gi.spacing));
        }
        const bool gi_contacts = ctx.gi_resolved && scene.global_illumination.probes.filter_radius > 0;
        compute_occlusion(commands, *view, scene.camera, ctx.main_projection, ao, detail_reach, gi_contacts, stats,
                          !merge);
    }
    if (want_contact) {
        const PassMarker contact_marker{commands, _gpu_markers, "kin3d.contact_shadows"};
        compute_contact_shadows(commands, *view, scene.camera, ctx.main_projection, contact, lights.sun.direction,
                                stats, !merge);
    }
    if (merge) {
        const PassMarker blur_marker{commands, _gpu_markers, "kin3d.ao_contact_blur"};
        blur_screen_space_both(commands, *view, ctx.main_projection, stats, scene.debug.graph_reference);
    }
    ctx.occluded = ctx.ao_wanted && stats.ao_dispatches > 0;
    ctx.contacted = want_contact && stats.contact_dispatches > 0;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    if (ctx.ray_shadow) {
        const auto& options = scene.lights.ray_query_shadow;
        const NativeRayShadow shadow{.camera = scene.camera,
                                     .toward_light = lights.sun.direction,
                                     .max_distance = options.max_distance,
                                     .normal_offset = options.normal_offset,
                                     .min_distance = options.min_distance};
        const PassMarker ray_marker{commands, _gpu_markers, "kin3d.ray_query_sun"};
        ctx.contacted =
            view->_ray_scene->record(*_owner->_frame, view->_ray_visibility, view->_ao_depth, view->_ao_normals,
                                     stats.ray_shadow_fallback, shadow, ctx.gpu_timestamps);
        stats.ray_shadow_active = ctx.contacted;
    }
#endif
    ctx.cloud_shadowed = ctx.cloud_map && cloud_shadow_screen(ctx);
    // (A view borrowing another's GI has no area lights' light: theirs is that view's, on its own pixels.)
    view->_gi.area_resolved =
        !_gi_borrowed && ctx.gi_resolved && gi_area(commands, *view, scene, ctx.main_projection, stats);
    // (Added to a float picture after the main pass: an HDR view's or temporal anti-aliasing's.)
    ctx.fog_sun = ctx.fog_sun_wanted && ctx.fog && (view->_hdr || ctx.taa) && fog_sun(commands, *view, ctx, stats);
    ctx.fog_volume =
        ctx.fog_volume_wanted && ctx.fog && (view->_hdr || ctx.taa) && fog_volume(commands, *view, ctx, stats);
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    near_light(ctx);
#endif
    stats.ssr_traces = 0;
    ctx.ssr = ctx.ssr_wanted && ssr_trace(ctx);
    if (ctx.ssr)
        ctx.lights_variant = true;
}

bool GpuRenderer3D::ensure_sss_targets(GpuView3D& view) {
    const u32 w = static_cast<u32>(view._size.x), h = static_cast<u32>(view._size.y);
    const auto sized = [&](const GpuTexture& t) { return t && t.width() == w && t.height() == h; };
    try {
        if (!sized(view._sss_light))
            view._sss_light = _device->create_target(w, h, hdr_format,
                                                     SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        if (!sized(view._sss_scattered))
            view._sss_scattered =
                _device->create_target(w, h, hdr_format,
                                       SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER |
                                           SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: subsurface targets not made", (LogFields{{.name = "reason", .value = e.what()}}));
        view._sss_light = {};
        view._sss_scattered = {};
        return false;
    }
    return true;
}

namespace {
// The subsurface spread's sample radii for a profile of radius 1 (subsurface_scatter.comp's params.radii): Burley's
// radial distribution F(r) = 1 - e^(-r)/4 - 3 e^(-r/3)/4 inverted at (i + 1/2) / count, by bisection.
std::array<f32, 32> subsurface_radii(u32 count) {
    std::array<f32, 32> radii{};
    for (u32 i = 0; i < count && i < radii.size(); ++i) {
        const f64 u = (static_cast<f64>(i) + 0.5) / static_cast<f64>(count);
        f64 low = 0.0, high = 64.0;
        for (int step = 0; step < 48; ++step) {
            const f64 r = 0.5 * (low + high);
            const f64 f = 1.0 - 0.25 * std::exp(-r) - 0.75 * std::exp(-r / 3.0);
            (f < u ? low : high) = r;
        }
        radii[i] = static_cast<f32>(0.5 * (low + high));
    }
    return radii;
}
} // namespace

bool GpuRenderer3D::subsurface_pass(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    if (!ctx.sss_wanted || !ctx.prepass_ran || !view->_ao_depth || !ensure_sss_targets(*view))
        return false;
    RenderDebugStats3D& stats = ctx.stats;
    // The scattering materials' share of their diffuse light: the main pass over them alone. What it counts is its own.
    const RenderDebugStats3D before = stats;
    ctx.subsurface_pass = true;
    ctx.subsurface_mode = 2;
    const bool drawn = main_pass(ctx);
    ctx.subsurface_pass = false;
    ctx.subsurface_mode = 0;
    const u32 draws = stats.draws - before.draws;
    stats = before;
    stats.subsurface_draws = draws;
    if (!drawn)
        return false;
    // The spread.
    const f32 w = static_cast<f32>(view->_size.x), h = static_cast<f32>(view->_size.y);
    const u32 samples = ctx.temporal ? 16u : 32u; // (temporal anti-aliasing averages the turn from frame to frame)
    static const std::array<f32, 32> radii16 = subsurface_radii(16), radii32 = subsurface_radii(32);
    const std::array<f32, 32>& radii = samples == 16 ? radii16 : radii32;
    struct {
        f32 unproject_xy[4], unproject_zw[4], size[4], shape[4], limits[4];
        f32 profiles[16][4];
        f32 radii[32], density[32];
    } u{};
    const Unprojection unproject = unproject_coefficients(ctx.main_projection);
    std::memcpy(u.unproject_xy, unproject.xy, sizeof(u.unproject_xy));
    std::memcpy(u.unproject_zw, unproject.zw, sizeof(u.unproject_zw));
    const f32 size[4] = {w, h, 1.0f / w, 1.0f / h};
    std::memcpy(u.size, size, sizeof(size));
    const bool orthographic = ctx.scene.camera.projection == Projection3D::Orthographic;
    u.shape[0] = static_cast<f32>(samples);
    u.shape[1] = ctx.temporal ? std::fmod(static_cast<f32>(view->_taa_frame) * 0.618034f, 1.0f) * 6.2831853f : 0.0f;
    u.shape[2] = ctx.main_projection.at(1, 1) * 0.5f * h; // pixels a unit spans at a distance of 1 (orthographic: any)
    u.shape[3] = orthographic ? 1.0f : 0.0f;
    u.limits[0] = 0.2f * h;
    for (u32 i = 0; i < ctx.sss_profile_count; ++i) {
        const LinearRgb r = ctx.sss_profiles[i];
        put(u.profiles[i], {std::max(r.r, 0.0f), std::max(r.g, 0.0f), std::max(r.b, 0.0f)},
            std::max({r.r, r.g, r.b, 1e-6f}));
    }
    std::memcpy(u.radii, radii.data(), sizeof(u.radii));
    // Burley's profile for d = 1 at each radius (its 1 / (8 pi) left out, as the shader's).
    for (u32 i = 0; i < samples; ++i) {
        u.density[i] = (std::exp(-radii[i]) + std::exp(-radii[i] / 3.0f)) / std::max(radii[i], 1e-6f);
    }
    const PassMarker marker{ctx.commands, _gpu_markers, "kin3d.subsurface_scatter"};
    const std::array<SDL_GPUTextureSamplerBinding, 2> inputs{
        SDL_GPUTextureSamplerBinding{view->_sss_light.handle(), _point_sampler},
        SDL_GPUTextureSamplerBinding{view->_ao_depth.handle(), _point_sampler}};
    if (!compute_pass(ctx.commands, _sss_scatter_pipeline, view->_sss_scattered, inputs, &u, sizeof(u)))
        return false;
    stats.subsurface_dispatches = 1;
    // What the decals cover keeps their light alone: the spread light is added over them.
    if (ctx.decals)
        cover_scattered(ctx);
    return true;
}

bool GpuRenderer3D::subsurface_combine(FrameCtx& ctx, SDL_GPURenderPass* pass, SDL_GPUTextureFormat depth_format,
                                       SDL_GPUTextureFormat format, u32 samples) {
    SDL_GPUGraphicsPipeline* p = _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                                       .fragment = _sss_combine_shader.handle(),
                                                                       .blend = GpuBlendMode::PremultipliedAdditive,
                                                                       .format = format,
                                                                       .layout = GpuVertexLayout::None,
                                                                       .depth_stencil = depth_format,
                                                                       .samples = sample_count(samples)});
    if (!p)
        return false;
    SDL_BindGPUGraphicsPipeline(pass, p);
    const SDL_GPUTextureSamplerBinding scattered{ctx.view->_sss_scattered.handle(), _point_sampler};
    SDL_BindGPUFragmentSamplers(pass, 0, &scattered, 1);
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    return true;
}

void GpuRenderer3D::record_gi_scene(FrameCtx& ctx) {
    // (A capture borrowing a view's GI builds none of its own: that view's probes light it.)
    ctx.gi = !_gi_borrowed && gi_scene(ctx.commands, *ctx.view, ctx.scene, ctx.stats);
}

void GpuRenderer3D::record_gi_probes(FrameCtx& ctx) {
    if (_gi_borrowed) {
        ctx.gi_lit = _lights_available && _gi_borrowed->_gi.lit && _gi_borrowed->_gi.irradiance;
        ctx.lights_variant = ctx.lights_variant || ctx.gi_lit;
    } else if (ctx.gi) {
        const Mat4f to_environment =
            Mat4f::rotation_y(ctx.sky_env_used ? 0.0f : -ctx.scene.lights.environment_rotation);
        ctx.gi_lit =
            _lights_available &&
            gi_probes(ctx.commands, *ctx.view, ctx.scene, ctx.environment, to_environment, ctx.stats, ctx.portal_sun,
                      ctx.sun_depth ? ctx.sun_depth->handle() : nullptr, ctx.sun_size ? 1.0f / f32(ctx.sun_size) : 0
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
                      ,
                      ctx.gpu_timestamps
#endif
            );
        ctx.lights_variant = ctx.lights_variant || ctx.gi_lit;
    }
}

} // namespace kin::gpu
