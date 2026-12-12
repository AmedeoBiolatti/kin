#include "gpu_renderer3d.hpp"

#include "embedded_gpu_shader.hpp"
#include "gpu_device.hpp"
#include "gpu_draw3d.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_material3d.hpp"
#include "gpu_memory.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_shadow_reach.hpp"
#include "gpu_sphere_cull4.hpp"
#include "gpu_visibility3d.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <kin/core/jobs.hpp>
#include <kin/platform/log.hpp>
#include <kin/render3d/frame_graph3d.hpp>
#include <kin/render3d/shadow_cascades3d.hpp>
#include <kin/render3d/taa3d.hpp>
#include <kin/renderer/color.hpp>
#include <kin/renderer/color_grading.hpp>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace kin::gpu {

namespace {

// Cache payloads intentionally retain their native scalar representation and
// field order. This writer adds no headers, padding, hashing or normalization.
class CacheBytes {
public:
    explicit CacheBytes(std::vector<u8>& bytes) : _bytes(bytes) {}
    void append(const void* data, std::size_t size) {
        const auto* begin = static_cast<const u8*>(data);
        _bytes.insert(_bytes.end(), begin, begin + size);
    }
    template <class T> void value(T value) {
        static_assert(std::is_trivially_copyable_v<T>);
        append(&value, sizeof(value));
    }
    void matrix(const Mat4f& m) { append(m.m, sizeof(m.m)); }
    void frustum(const GpuFrustum& f) {
        value(f.count);
        append(f.planes.data(), sizeof(Vec4f) * f.count);
    }

private:
    std::vector<u8>& _bytes;
};

void shadow_sampler_key(CacheBytes& payload, const Material3D& material, const GpuTextureBackend* texture,
                        u32 anisotropy, i32 bias) {
    const auto mode = texture ? texture->scale_mode() : ScaleMode::Linear;
    const auto sampler =
        material.texture_samplers[0].value_or(legacy_sampler3d(mode, material.wrap_u, material.wrap_v));
    const bool quality = texture && texture->mipmapped() && sampler.mip != MipFilter3D::None &&
                         sampler.min == TextureFilter3D::Linear && sampler.mag == TextureFilter3D::Linear;
    payload.value(sampler_identity(material.texture_samplers[0]));
    payload.value(mode);
    payload.value(quality ? anisotropy : 1u);
    payload.value(quality ? bias : 0);
}

struct DepthFormat {
    SDL_GPUTextureFormat format;
    u32 bits;
    bool floating;
};

// Reverse Z keeps a float depth buffer precise out to the far plane; the
// fixed-point ones lose detail with distance.
constexpr std::array<DepthFormat, 3> depth_formats{{
    {SDL_GPU_TEXTUREFORMAT_D32_FLOAT, 32, true},
    {SDL_GPU_TEXTUREFORMAT_D24_UNORM, 24, false},
    {SDL_GPU_TEXTUREFORMAT_D16_UNORM, 16, false},
}};

const DepthFormat* best_depth_format(SDL_GPUDevice* device) {
    for (const DepthFormat& depth : depth_formats) {
        if (SDL_GPUTextureSupportsFormat(device, depth.format, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET)) {
            return &depth;
        }
    }
    return nullptr;
}

// Samples a pixel can take with both `colour` and `depth` at that count.
u32 max_samples(SDL_GPUDevice* device, SDL_GPUTextureFormat colour, SDL_GPUTextureFormat depth) {
    constexpr std::array<std::pair<SDL_GPUSampleCount, u32>, 3> counts{
        {{SDL_GPU_SAMPLECOUNT_8, 8}, {SDL_GPU_SAMPLECOUNT_4, 4}, {SDL_GPU_SAMPLECOUNT_2, 2}}};
    for (const auto& [count, samples] : counts) {
        if (SDL_GPUTextureSupportsSampleCount(device, colour, count) &&
            SDL_GPUTextureSupportsSampleCount(device, depth, count)) {
            return samples;
        }
    }
    return 1;
}

// Where the screen-space reflections' buffer keeps what: the trace's grid (half the view's size, three words a texel),
// then the previous frame's picture as a pyramid from the grid's size down (each level half the one before, at most
// six), two words a texel.
// The shaders' output flag (FrameUniforms flags.x): 0 as it is, 1 sRGB-encoded (a gamma target), 2 compressed
// (ViewOptions3D::compress: x / (1 + x)) then encoded, 3 compressed only.
f32 output_flag(bool encode, bool compress) {
    return compress ? (encode ? 2.0f : 3.0f) : (encode ? 1.0f : 0.0f);
}
struct SsrLayout {
    u32 w = 1, h = 1;   // the trace's grid: a texel a pixel of the part rendered
    u32 pw = 1, ph = 1; // the pyramid's level 0: half that
    u32 levels = 0, pyramid_word = 0, words = 0;
};
// The reflections' buffer for a view `size` rendering `part` of it (View3D::set_render_size): the trace's grid (a texel
// a pixel: a half-size one stepped every reflected edge in twos) and the pyramid's levels (from half the part: it is
// read blurred) are the part's, where they sit and the buffer's words the whole's, so that a pyramid kept one frame is
// where the next reads it whatever part that one renders (it reads it at the grid it was kept at).
SsrLayout ssr_layout(Vec2i size, Vec2i part) {
    const auto whole = [](i32 v) { return std::max(1u, static_cast<u32>(v)); };
    const auto half = [](i32 v) { return std::max(1u, (static_cast<u32>(v) + 1) / 2); };
    SsrLayout l;
    l.w = whole(std::min(part.x, size.x));
    l.h = whole(std::min(part.y, size.y));
    l.pw = half(std::min(part.x, size.x));
    l.ph = half(std::min(part.y, size.y));
    l.pyramid_word = whole(size.x) * whole(size.y) * 3;
    l.words = l.pyramid_word;
    for (u32 w = half(size.x), h = half(size.y), levels = 0; levels < 6; ++levels) {
        l.words += w * h * 2;
        if (w == 1 && h == 1)
            break;
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    for (u32 w = l.pw, h = l.ph; l.levels < 6;) {
        ++l.levels;
        if (w == 1 && h == 1)
            break;
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    return l;
}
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
    f32 shadow[4];                               // cascades, 0, a texel (uv)
    f32 cascade_bias[max_shadow_cascades * 4];   // per cascade: depth bias, normal offset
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
    f32 detail[4];       // full-weight detail reach beneath the GI lookup offset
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
// shadow_mask.frag's and pick_mask.frag's.
struct CutoffUniforms {
    f32 cutoff[4]; // the alpha below which nothing is drawn
    f32 uv[4];     // the maps' scale and offset (Material3D::uv_scale, uv_offset)
};
static_assert(sizeof(CutoffUniforms) == 32);
// The stretches each ray of the fog's sunlit share is walked in (closer together near the camera).
constexpr u32 fog_sun_steps = 16;
// fog_volume.comp's Params (Fog3D::volumetric).
struct FogVolumeUniforms {
    f32 eye[4];     // w: the volume's depth
    f32 forward[4]; // w: lights
    f32 ray00[4];   // the top-left corner's ray at view depth 1
    f32 ray_x[4];
    f32 ray_y[4];
    f32 size[4];   // cells; w: the history's share
    f32 jitter[4]; // the points' offset in their cells; w: the lobe's anisotropy
    f32 previous[16];
    f32 previous_eye[4];
    f32 previous_forward[4]; // w: 1 with a history
    FogParamUniforms fog;
    f32 sun[4];       // toward the sun; w: its shadow's strength
    f32 sun_light[4]; // 0: the sun not in the volume
    f32 fill[4];      // toward the fill light
    f32 fill_light[4];
    f32 sun_matrix[4 * 16];
    f32 sun_end[4];
    f32 sun_bias[4];
    f32 sun_shadow[4]; // cascades (0: none), the view depth they reach
    f32 cloud_map[4];  // the clouds' shadow (kin_cloud_shadow's map and toward; toward.w 0: none)
    f32 cloud_toward[4];
};
static_assert(sizeof(FogVolumeUniforms) == 672);
// fog_volume_depth.comp's.
struct FogReachUniforms {
    f32 unproject_zw[4];
    f32 sizes[4]; // the columns, the depth's size
    f32 tile[4];  // pixels a column across and down; 0 the tiles' step, 1 the neighbourhood's
};
static_assert(sizeof(FogReachUniforms) == 48);
// fog_volume_integrate.comp's.
struct FogIntegrateUniforms {
    f32 eye[4];
    f32 ray00[4];
    f32 ray_x[4];
    f32 ray_y[4];
    f32 size[4]; // cells; w: 1 - the fog's greatest opacity
};
static_assert(sizeof(FogIntegrateUniforms) == 80);
// clouds_trace.comp's.
struct CloudTraceUniforms {
    f32 to_world[16];
    f32 eye[4]; // w: the frame's number
    f32 size[4];
    CloudParamUniforms clouds;
    AtmosphereUniforms atmosphere;
    FogParamUniforms fog;
    f32 unproject_xy[4]; // the pre-pass's depth to view space (gtao.comp's)
    f32 unproject_zw[4];
    f32 depth[4]; // the depth's size, 1 when it bounds the rays
};
static_assert(sizeof(CloudTraceUniforms) == 464);
// clouds_resolve.comp's.
struct CloudResolveUniforms {
    f32 to_world[16];
    f32 previous[16];
    f32 eye[4];
    f32 size[4]; // the texels, the history's share, 1 with a history
};
static_assert(sizeof(CloudResolveUniforms) == 160);
// cloud_shadow.comp's.
struct CloudShadowUniforms {
    f32 map[4];    // kin_cloud_shadow's
    f32 toward[4]; // w: samples
    f32 size[4];
    CloudParamUniforms clouds;
};
static_assert(sizeof(CloudShadowUniforms) == 224);
// cloud_shadow_screen.comp's.
struct CloudScreenUniforms {
    f32 to_world[16];
    f32 unproject_xy[4];
    f32 unproject_zw[4];
    f32 sizes[4];
    f32 map[4];
    f32 toward[4];
};
static_assert(sizeof(CloudScreenUniforms) == 144);
// clouds_env.frag's.
struct CloudEnvUniforms {
    f32 eye[4];
    f32 target[4];
    CloudParamUniforms clouds;
    AtmosphereUniforms atmosphere;
    FogParamUniforms fog; // (not read)
};
static_assert(sizeof(CloudEnvUniforms) == 352);
// Samples along the sun's ray through the layer for each texel of the clouds' shadow map.
constexpr u32 cloud_shadow_steps = 48;

// Whether Scene3D::clouds has anything to draw: on, some coverage and density, a layer. (Any camera: an orthographic
// one's rays are parallel, each from its pixel's point on the near plane.)
bool clouds_possible(const Clouds3D& c, const Camera3D&) {
    return c.enabled && c.coverage > 0.0f && c.density > 0.0f && std::isfinite(c.bottom) && std::isfinite(c.top) &&
           c.top != c.bottom;
}
// sky.frag's slot 1 (slot 0 of sky_velocity_only.frag).
struct SkyUniforms {
    f32 inverse_view_projection[16];
    f32 view_projection[16];
    f32 prior_view_projection[16];
    f32 target[4]; // the picture's size, 1 to show the panorama, 1 when orthographic
    f32 camera[4];
    f32 forward[4];
    f32 disc[4]; // the sun's angular radius, the moon's, the sun disc's radiance over its light, the stars' brightness
    f32 moon_color[4]; // the moon disc's radiance, 1 when drawn
    AtmosphereUniforms atmosphere;
    FogParamUniforms fog;
};
static_assert(sizeof(SkyUniforms) == 416);
// sky_env.frag's.
struct SkyEnvUniforms {
    f32 target[4];
    AtmosphereUniforms atmosphere;
};
static_assert(sizeof(SkyEnvUniforms) == 96);
// P3c. A sprite in the storage buffer (particle.vert's Particle), and the draw's two blocks (particle.vert's
// ParticleDraw in vertex slot 0, kin_particle_fragment.inc.glsl's ParticleFrag in fragment slot 0): vec4s and mat4s
// all, so no padding to get wrong.
struct GpuParticle3D {
    f32 position_size[4]; // the centre, the width
    f32 colour[4];        // linear, straight alpha
    f32 axis_rotation[4]; // the velocity (Stretched), the rotation
    f32 frame[4];         // the flipbook frame
};
static_assert(sizeof(GpuParticle3D) == 64);
GpuParticle3D pack_particle(const ParticleSprite3D& p) {
    return {{p.position.x, p.position.y, p.position.z, p.size},
            {p.colour.r, p.colour.g, p.colour.b, p.alpha},
            {p.velocity.x, p.velocity.y, p.velocity.z, p.rotation},
            {p.frame, 0, 0, 0}};
}

struct ParticleDrawUniforms {
    f32 view_projection[16];
    f32 right[4];
    f32 up[4];
    f32 eye[4]; // w: 1 orthographic
    f32 forward[4];
    f32 axis[4];    // w: the facing
    f32 atlas[4];   // columns, rows, frames, 1 to mix two frames
    f32 stretch[4]; // seconds, least length
    u32 first[4];   // the batch's first sprite, 1 when fogged
    f32 sun_direction[4];
    f32 sun_light[4];
    FogParamUniforms fog;
    AtmosphereUniforms sky;
    f32 clip[4] = {0.0f, 0.0f, 0.0f, 1.0f}; // Camera3D::clip_plane
};
static_assert(sizeof(ParticleDrawUniforms) == 384);
struct ParticleFragUniforms {
    f32 tint[4];
    f32 flags[4];     // encode, decode the texture, the blend, 1 with a texture
    f32 disc[4];      // the disc's softness, its ring, the soft fade's distance
    f32 unproject[4]; // the inverse projection's e f g h
};
static_assert(sizeof(ParticleFragUniforms) == 64);
struct ParticleLightUniforms {
    f32 counts[4];
    f32 points[max_lights * 8];
    f32 spots[max_spot_lights * 16];
};
static_assert(sizeof(ParticleLightUniforms) == 1552);
// The most sprites a render draws (64 bytes each in video memory); the rest are dropped, said once.
constexpr u32 max_particles_a_frame = 1u << 20;
constexpr u32 min_particle_buffer = 64u * 1024u;
// How much brighter than the sky's light the moon's disc is drawn: the moon's light is a sky-scale one (0.1 at full
// moon).
constexpr f32 moon_disc_gain = 20.0f;
// The sky's panorama for image-based light: its size (2:1), as the environment filter wants it.
constexpr u32 sky_env_width = 256, sky_env_height = 128;

// All compute shaders use one uniform block. Resource counts and workgroup
// dimensions are explicit at the call site; unspecified create-info fields stay zero.
struct ComputeSpec {
    u32 samplers = 0;
    u32 readonly_buffers = 0, readwrite_buffers = 0;
    u32 readwrite_textures = 1;
    u32 threads_x = 8, threads_y = 8, threads_z = 1;
    u32 uniform_buffers = 1;
};
SDL_GPUComputePipeline* make_compute(SDL_GPUDevice* device, std::string_view file, ComputeSpec spec) {
    const std::span<const unsigned char> code = embedded_gpu_shader(file);
    if (code.empty())
        return nullptr;
    SDL_GPUComputePipelineCreateInfo info{};
    info.code = code.data();
    info.code_size = code.size();
    info.entrypoint = "main";
    info.format = SDL_GPU_SHADERFORMAT_SPIRV;
    info.num_samplers = spec.samplers;
    info.num_readonly_storage_buffers = spec.readonly_buffers;
    info.num_readwrite_storage_buffers = spec.readwrite_buffers;
    info.num_readwrite_storage_textures = spec.readwrite_textures;
    info.num_uniform_buffers = spec.uniform_buffers;
    info.threadcount_x = spec.threads_x;
    info.threadcount_y = spec.threads_y;
    info.threadcount_z = spec.threads_z;
    return SDL_CreateGPUComputePipeline(device, &info);
}

// The light whose numbers (local_a, local_b) map `m` takes (kin_local_light).
u32 local_light_of(u32 m) {
    return m < max_spot_shadow_maps ? m : max_spot_shadow_maps + (m - max_spot_shadow_maps) / cube_faces;
}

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

// Whether Fog3D::volumetric has anything to do: the fog on with air in it, a perspective camera, a volume with depth.
bool fog_volume_possible(const Fog3D& fog, const Camera3D& camera) {
    const VolumetricFog3D& v = fog.volumetric;
    return fog.enabled && v.enabled && v.intensity > 0.0f && v.distance > 0.0f && fog.max_opacity > 0.0f &&
           (fog.density > 0.0f || fog.height_density > 0.0f) && camera.projection == Projection3D::Perspective;
}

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

Texture GpuView3D::texture() const {
    return Texture{_resolved};
}

bool GpuRenderer3D::supported(SDL_GPUDevice* device) {
    return device && best_depth_format(device);
}

GpuRenderer3D::GpuRenderer3D(GpuRenderer2DBackend& owner, GpuDevice& device)
    : _owner(&owner), _device(&device), _post(owner, device, _fullscreen_shader, _capabilities) {
    _capabilities.shared_preparation = true;
    for (std::size_t i = 0; i < _srgb_to_linear.size(); ++i) {
        _srgb_to_linear[i] = srgb_to_linear(static_cast<f32>(i) / 255.0f);
    }
    SDL_GPUDevice* handle = device.handle();
    const DepthFormat* depth = best_depth_format(handle);
    if (!depth) {
        KIN_LOG_WARN("render", "3D: the device has no depth format");
        return;
    }
    _depth_format = depth->format;
    _capabilities.depth_bits = depth->bits;
    _capabilities.morph_targets = true; // a vertex buffer rewritten by an upload: every device
    // And blended on the GPU where compute can write a vertex buffer: morph_blend.comp (else blended on the CPU).
    _morph_pipeline = make_compute(
        handle, "morph_blend.comp.spv",
        {.readonly_buffers = 2, .readwrite_buffers = 1, .readwrite_textures = 0, .threads_x = 64, .threads_y = 1});
    _capabilities.depth_float = depth->floating;
    _capabilities.max_samples = max_samples(handle, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, _depth_format);
    _capabilities.max_samples_hdr = max_samples(handle, hdr_format, _depth_format);
    // SDL makes its devices with anisotropic filtering (Vulkan's samplerAnisotropy, which promises 16; Direct3D 12's
    // and Metal's most is 16).
    _capabilities.max_anisotropy = 16;
    // Metal's samplers have no mip bias (SDL drops it there).
    _capabilities.texture_lod_bias = std::string_view(device.driver_name()) != "metal";
    // Shadow maps: a depth format that can also be sampled, as an array (a
    // layer a cascade; one layer is the single map).
    for (const SDL_GPUTextureFormat format : {SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTUREFORMAT_D16_UNORM}) {
        if (SDL_GPUTextureSupportsFormat(handle, format, SDL_GPU_TEXTURETYPE_2D_ARRAY,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER)) {
            _shadow_format = format;
            break;
        }
    }
    const char* name = SDL_GetStringProperty(SDL_GetGPUDeviceProperties(handle), SDL_PROP_GPU_DEVICE_NAME_STRING, "");
    {
        std::string lowered = name ? name : "";
        std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        for (const char* software : {"llvmpipe", "lavapipe", "swiftshader", "microsoft basic render"}) {
            if (lowered.find(software) != std::string::npos) {
                _capabilities.software = true;
            }
        }
    }
    KIN_LOG_INFO_F(
        "render", "3D views available",
        (LogFields{{.name = "device", .value = name ? name : ""},
                   {.name = "depth_bits", .value = std::to_string(_capabilities.depth_bits)},
                   {.name = "max_samples", .value = std::to_string(_capabilities.max_samples)},
                   {.name = "max_samples_hdr", .value = std::to_string(_capabilities.max_samples_hdr)},
                   {.name = "shadows", .value = _shadow_format != SDL_GPU_TEXTUREFORMAT_INVALID ? "true" : "false"}}));
    try {
        _vertex_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh.vert.spv",
                                                  /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/1);
        _fragment_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh.frag.spv",
                                                    /*uniform_buffers=*/2, /*samplers=*/10);
        _shadow_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "shadow.frag.spv");
        // The shadow vertex shaders also read a cascade's list of copies.
        _shadow_mask_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "shadow_mask.vert.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/2);
        _shadow_mask_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "shadow_mask.frag.spv",
                                                       /*uniform_buffers=*/1, /*samplers=*/1);
        _shadow_vertex_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "shadow.vert.spv",
                                                         /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/2);
        _fullscreen_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "fullscreen.vert.spv");
        _portal_shadow_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "portal_shadow.frag.spv", 1, 0);
        _post._bloom_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "bloom.frag.spv",
                                                       /*uniform_buffers=*/1, /*samplers=*/1);
        _post._output_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "view_output.frag.spv",
                                                        /*uniform_buffers=*/1, /*samplers=*/2);
        _pick_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "pick.frag.spv");
        _pick_mask_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "pick_mask.frag.spv",
                                                     /*uniform_buffers=*/1, /*samplers=*/1);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: meshes not drawn", (LogFields{{.name = "reason", .value = e.what()}}));
    }
    try {
        _sun_unclipped_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "shadow_unclipped.vert.spv", 1, 0, 2);
        _sun_mask_unclipped_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "shadow_mask_unclipped.vert.spv", 1, 0, 2);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: using general sun shadow shaders",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    try {
        _shadow_restore_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "shadow_restore.frag.spv", 1, 1);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: static shadow depth reuse unavailable",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    try {
        _visibility_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "visibility.frag.spv", 2, 0);
        _visibility_mask_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "visibility_mask.frag.spv", 2, 1);
        _capabilities.visibility_pass =
            bool(_visibility_shader) && bool(_visibility_mask_shader) && bool(_vertex_shader) &&
            SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER) &&
            SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: visibility masks unavailable",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    {
        try {
            _indexed_vertex =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_indexed.vert.spv", 1, 0, 2);
            _indexed_unlit_vertex =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_unlit_indexed.vert.spv", 1, 0, 2);
            _indexed_unlit_textured_vertex = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX,
                                                                      "mesh_unlit_textured_indexed.vert.spv", 1, 0, 2);
            _indexed_prepass_vertex =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass_indexed.vert.spv", 1, 0, 2);
            _retained_enabled = true;
        } catch (const std::exception& e) {
            KIN_LOG_WARN_F("render", "3D: retained instances unavailable",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    try {
        _draw_material_vertex =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_material.vert.spv", 1, 0, 2);
        const std::array<const char*, 4> names{"mesh_material.frag.spv", "mesh_material_fog.frag.spv",
                                               "mesh_material_light.frag.spv", "mesh_material_light_fog.frag.spv"};
        for (u32 i = 0; i < names.size(); ++i)
            _draw_material_fragments[i] =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, names[i], 2 + u32(i & 1) + u32(i >= 2),
                                         (i >= 2 ? 15 : 10) + u32(i & 1), i >= 2 ? 6 : 1); // (a fog one: uFogVolume)
        _draw_materials_available = true;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: retained draw materials unavailable",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    try {
        const std::array<const char*, 4> names{"mesh_material_opaque.frag.spv", "mesh_material_opaque_fog.frag.spv",
                                               "mesh_material_opaque_light.frag.spv",
                                               "mesh_material_opaque_light_fog.frag.spv"};
        for (u32 i = 0; i < names.size(); ++i)
            _opaque_material_fragments[i] =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, names[i], 2 + u32(i & 1) + u32(i >= 2),
                                         (i >= 2 ? 15 : 10) + u32(i & 1), i >= 2 ? 6 : 1);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: discard-free opaque materials unavailable; using general shaders",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    {
        try {
            _unlit_vertex_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_unlit.vert.spv", 1, 0, 1);
            _unlit_textured_vertex_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_unlit_textured.vert.spv", 1, 0, 1);
            _unlit_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_unlit.frag.spv", 2, 0);
            _unlit_textured_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_unlit_textured.frag.spv", 2, 1);
            _unlit_mask_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_unlit_mask.frag.spv", 2, 0);
            _unlit_textured_mask_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                                   "mesh_unlit_textured_mask.frag.spv", 2, 1);
            _unlit_available = true;
        } catch (const std::exception& e) {
            KIN_LOG_WARN_F("render", "3D: unlit specialization unavailable",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    // Skinned meshes (Scene3D::draw_skinned): the same placing with the vertex posed by its joints first. Storage
    // buffers: the instances, [the shadow vertex shaders' list of copies,] the frame's joint matrices and each copy's
    // first one.
    try {
        _mesh_skinned_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_skinned.vert.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/3);
        // The velocity variants also read the copies' matrices of the frame before, and the joints of the frame before
        // with where each copy's start there.
        _mesh_skinned_velocity_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_skinned_velocity.vert.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/6);
        _prepass_skinned_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass_skinned.vert.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/3);
        _prepass_velocity_skinned_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass_velocity_skinned.vert.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/6);
        _shadow_skinned_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "shadow_skinned.vert.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/4);
        _shadow_mask_skinned_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "shadow_mask_skinned.vert.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/4);
        _skinning_available = true;
        _capabilities.skinning = true;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: skinned meshes not drawn", (LogFields{{.name = "reason", .value = e.what()}}));
    }
    // Ambient occlusion and contact shadows: a pre-pass and compute shaders, needing a depth
    // that can be sampled, a two-float colour target and an R8 storage
    // texture. Without any of them it is off (said once, when asked for).
    try {
        _prepass_vertex_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass.vert.spv",
                                                          /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/1);
        _prepass_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "prepass.frag.spv");
        _prepass_mask_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "prepass_mask.frag.spv",
                                                        /*uniform_buffers=*/1, /*samplers=*/1);
        for (const SDL_GPUTextureFormat format : {SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTUREFORMAT_D24_UNORM}) {
            if (SDL_GPUTextureSupportsFormat(handle, format, SDL_GPU_TEXTURETYPE_2D,
                                             SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET |
                                                 SDL_GPU_TEXTUREUSAGE_SAMPLER)) {
                _ao_depth_format = format;
                break;
            }
        }
        if (_ao_depth_format == SDL_GPU_TEXTUREFORMAT_INVALID) {
            throw std::runtime_error("no depth format that can be sampled");
        }
        if (!SDL_GPUTextureSupportsFormat(handle, ao_normal_format, SDL_GPU_TEXTURETYPE_2D,
                                          SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER)) {
            throw std::runtime_error("no two-float colour target");
        }
        _capabilities.geometry_pass =
            SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_D32_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        if (!SDL_GPUTextureSupportsFormat(handle, ao_format, SDL_GPU_TEXTURETYPE_2D,
                                          SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE)) {
            throw std::runtime_error("no RG8 storage texture for AO");
        }
        if (!SDL_GPUTextureSupportsFormat(handle, contact_format, SDL_GPU_TEXTURETYPE_2D,
                                          SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE)) {
            throw std::runtime_error("no R8 storage texture for contact shadows");
        }
        SDL_GPUSamplerCreateInfo point{};
        point.min_filter = point.mag_filter = SDL_GPU_FILTER_NEAREST;
        point.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        point.address_mode_u = point.address_mode_v = point.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        _point_sampler = SDL_CreateGPUSampler(handle, &point);
        _gtao_pipeline = make_compute(handle, "gtao.comp.spv", {.samplers = 2});
        _ao_blur_pipeline = make_compute(handle, "ao_blur.comp.spv", {.samplers = 2});
        _contact_blur_pipeline = make_compute(handle, "contact_blur.comp.spv", {.samplers = 2});
        _ao_upsample_pipeline = make_compute(handle, "ao_upsample.comp.spv", {.samplers = 3});
        _ao_blur_both_pipeline =
            make_compute(handle, "ao_blur_both.comp.spv",
                         {.samplers = 3, .readwrite_textures = 2}); // optional: two dispatches without
        _contact_pipeline = make_compute(handle, "contact.comp.spv", {.samplers = 2});
        // The occlusion over a linear depth chain; without these (or R32F storage) the first one is used.
        if (SDL_GPUTextureSupportsFormat(handle, hiz_format, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE)) {
            _gtao_chain_pipeline = make_compute(handle, "gtao_chain.comp.spv", {.samplers = 2});
            _ao_blur_chain_pipeline = make_compute(handle, "ao_blur_chain.comp.spv", {.samplers = 2});
            _contact_blur_chain_pipeline = make_compute(handle, "contact_blur_chain.comp.spv", {.samplers = 2});
            _ao_blur_both_chain_pipeline =
                make_compute(handle, "ao_blur_both_chain.comp.spv", {.samplers = 3, .readwrite_textures = 2});
            _ao_chain_pipeline = make_compute(handle, "ao_depth_chain.comp.spv",
                                              {.samplers = 1,
                                               .readonly_buffers = 0,
                                               .readwrite_buffers = 0,
                                               .readwrite_textures = ao_chain_levels,
                                               .threads_x = 16,
                                               .threads_y = 16});
        }
        if (!_point_sampler || !_gtao_pipeline || !_ao_blur_pipeline || !_contact_pipeline || !_contact_blur_pipeline) {
            throw std::runtime_error(std::string{"compute pipelines not made: "} + SDL_GetError());
        }
        _ao_available = true;
        // Decals read the pre-pass's depth and normals: made with it.
        try {
            _decal_vertex_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "decal.vert.spv",
                                         /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/1);
            _decal_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "decal.frag.spv",
                                                     /*uniform_buffers=*/4, /*samplers=*/14);
            _decal_baked_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "decal_baked.frag.spv",
                                                           /*uniform_buffers=*/4, /*samplers=*/15);
            _decal_cover_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "decal_cover.frag.spv",
                                                           /*uniform_buffers=*/1, /*samplers=*/4);
            _capabilities.decals = true;
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: decals not available", (LogFields{{.name = "reason", .value = e.what()}}));
        }
    } catch (const std::exception& e) {
        KIN_LOG_INFO_F("render", "3D: ambient occlusion and contact shadows not available",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    // The fog's sunlight through the sun's shadows (Fog3D::sun_shadows), on what the pre-pass drew: without it, the
    // sun's in-scattering stays unshadowed.
    if (_ao_available) {
        try {
            _fog_sun_apply_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                             "fog_sun_apply.frag.spv", /*uniform_buffers=*/1,
                                                             /*samplers=*/2);
            _fog_sun_pipeline = make_compute(handle, "fog_sun.comp.spv", {.samplers = 3});
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: the fog's shadowed sunlight not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
        // The lights' light in the fog's air (Fog3D::volumetric): two volumes of RGBA16F written and sampled.
        try {
            constexpr SDL_GPUTextureUsageFlags usage =
                SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
            if (!SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTURETYPE_3D,
                                              usage)) {
                throw std::runtime_error("no RGBA16F storage volume");
            }
            _fog_volume_apply_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                                "fog_volume_apply.frag.spv", /*uniform_buffers=*/1,
                                                                /*samplers=*/2);
            _fog_volume_pipeline = make_compute(handle, "fog_volume.comp.spv",
                                                {.samplers = 6,
                                                 .readonly_buffers = 1,
                                                 .threads_x = 4,
                                                 .threads_y = 4,
                                                 .threads_z = 4,
                                                 .uniform_buffers = 2});
            _fog_volume_integrate_pipeline = make_compute(handle, "fog_volume_integrate.comp.spv", {.samplers = 2});
            _fog_volume_depth_pipeline = make_compute(handle, "fog_volume_depth.comp.spv", {.samplers = 1});
            if (!_fog_volume_pipeline || !_fog_volume_integrate_pipeline || !_fog_volume_depth_pipeline) {
                throw std::runtime_error(std::string{"compute pipelines not made: "} + SDL_GetError());
            }
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: the lights' light in the fog not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
            for (SDL_GPUComputePipeline** p :
                 {&_fog_volume_pipeline, &_fog_volume_integrate_pipeline, &_fog_volume_depth_pipeline}) {
                if (*p) {
                    SDL_ReleaseGPUComputePipeline(handle, *p);
                    *p = nullptr;
                }
            }
        }
    }
    // Temporal anti-aliasing: the velocity pre-pass, four-float colour targets
    // to draw it into and a float storage texture for the history, over what
    // the pre-pass already needs.
    if (_ao_available) {
        try {
            _prepass_velocity_vertex_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass_velocity.vert.spv",
                                         /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/2);
            _prepass_velocity_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "prepass_velocity.frag.spv");
            try { // optional: without them a morphing mesh's velocity is its copy's alone
                _prepass_velocity_morph_vertex_shader =
                    GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass_velocity_morph.vert.spv",
                                             /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/3);
                if (_skinning_available)
                    _prepass_velocity_morph_skinned_vertex_shader = GpuShader::from_embedded(
                        device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass_velocity_morph_skinned.vert.spv",
                        /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/7);
            } catch (const std::exception& e) {
                KIN_LOG_INFO_F("render", "3D: morph target velocity not available",
                               (LogFields{{.name = "reason", .value = e.what()}}));
            }
            _prepass_velocity_mask_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "prepass_velocity_mask.frag.spv",
                                         /*uniform_buffers=*/1, /*samplers=*/1);
            _mesh_velocity_vertex_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_velocity.vert.spv",
                                         /*uniform_buffers=*/1, /*samplers=*/0, /*storage_buffers=*/2);
            _mesh_velocity_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_velocity.frag.spv",
                                         /*uniform_buffers=*/2, /*samplers=*/10);
            if (!SDL_GPUTextureSupportsFormat(handle, hdr_format, SDL_GPU_TEXTURETYPE_2D,
                                              SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER) ||
                !SDL_GPUTextureSupportsFormat(handle, hdr_format, SDL_GPU_TEXTURETYPE_2D,
                                              SDL_GPU_TEXTUREUSAGE_SAMPLER |
                                                  SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE)) {
                throw std::runtime_error("no four-float colour target or storage texture");
            }
            _taa_pipeline = make_compute(handle, "taa.comp.spv", {.samplers = 6, .readwrite_textures = 2});
            if (!_taa_pipeline) {
                throw std::runtime_error(std::string{"compute pipeline not made: "} + SDL_GetError());
            }
            _particle_temporal_vertex =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_temporal.vert.spv", 4, 0, 2);
            _reactive_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "taa_reactive.frag.spv", 1, 1);
            _taa_available = true;
            _taa_depth_sampled =
                SDL_GPUTextureSupportsFormat(handle, _depth_format, SDL_GPU_TEXTURETYPE_2D,
                                             SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: temporal anti-aliasing not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    _capabilities.ambient_occlusion = _capabilities.contact_shadows = _ao_available;
    _capabilities.temporal_aa = _taa_available;
    if (_taa_available && _taa_depth_sampled &&
        SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R16_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                     SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE))
        _taau_pipeline = make_compute(handle, "taau.comp.spv", {.samplers = 7, .readwrite_textures = 3});
    if (_taau_pipeline)
        _taau_output_pipeline = make_compute(handle, "taau_output.comp.spv", {.samplers = 2, .readwrite_textures = 1});
    _capabilities.temporal_upscaling = _taau_pipeline && _taau_output_pipeline;
    // Motion blur (CameraEffects3D::motion_blur) reads the temporal resolve's velocity: four small compute passes into
    // four-half targets (which TAA's history already needs).
    if (_taa_available) {
        _blur_prepare_pipeline = make_compute(handle, "motion_blur_prepare.comp.spv", {.samplers = 2});
        _blur_tiles_pipeline = make_compute(handle, "motion_blur_tiles.comp.spv", {.samplers = 1});
        _blur_neighbours_pipeline = make_compute(handle, "motion_blur_neighbours.comp.spv", {.samplers = 1});
        _blur_gather_pipeline = make_compute(handle, "motion_blur.comp.spv", {.samplers = 3});
    }
    _capabilities.motion_blur =
        _blur_prepare_pipeline && _blur_tiles_pipeline && _blur_neighbours_pipeline && _blur_gather_pipeline;
    // Depth of field: six compute passes over four-half targets, reading a sampled depth.
    if (_taa_available) {
        _dof_focus_pipeline = make_compute(handle, "dof_focus.comp.spv", {.samplers = 2});
        _dof_prepare_pipeline = make_compute(handle, "dof_prepare.comp.spv", {.samplers = 3, .readwrite_textures = 2});
        _dof_tiles_pipeline = make_compute(handle, "dof_tiles.comp.spv", {.samplers = 1, .uniform_buffers = 0});
        _dof_spread_pipeline = make_compute(handle, "dof_spread.comp.spv", {.samplers = 1});
        _dof_gather_pipeline = make_compute(handle, "dof_gather.comp.spv", {.samplers = 3, .readwrite_textures = 2});
        _dof_combine_pipeline = make_compute(handle, "dof_combine.comp.spv", {.samplers = 5});
    }
    // The glow's chain and the lens' flares (Glow3D).
    if (_taa_available) {
        _post._glow_down_pipeline = make_compute(handle, "glow_down.comp.spv", {.samplers = 1});
        _post._glow_up_pipeline = make_compute(handle, "glow_up.comp.spv", {.samplers = 2});
        _post._glow_flare_pipeline = make_compute(handle, "glow_flare.comp.spv", {.samplers = 1});
        _post._glow_streak_pipeline = make_compute(handle, "glow_streak.comp.spv", {.samplers = 1});
        _post._glow_compose_pipeline = make_compute(handle, "glow_compose.comp.spv", {.samplers = 5});
    }
    _capabilities.glow = _post._glow_down_pipeline && _post._glow_up_pipeline && _post._glow_flare_pipeline &&
                         _post._glow_streak_pipeline && _post._glow_compose_pipeline;
    // Subsurface scattering: the spread in compute over four-half targets, the add-back a full-screen draw; it reads
    // the pre-pass's depth (so needs the ambient occlusion's targets).
    if (_taa_available && _ao_available) {
        _sss_scatter_pipeline = make_compute(handle, "subsurface_scatter.comp.spv", {.samplers = 2});
        try {
            _sss_combine_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                           "subsurface_combine.frag.spv", /*uniform_buffers=*/0,
                                                           /*samplers=*/1);
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: subsurface scattering not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    _capabilities.subsurface = _sss_scatter_pipeline && _sss_combine_shader;
    _capabilities.depth_of_field = _dof_focus_pipeline && _dof_prepare_pipeline && _dof_tiles_pipeline &&
                                   _dof_spread_pipeline && _dof_gather_pipeline && _dof_combine_pipeline;
    // Global illumination (G5): its compute, before any mesh is made (their buffers are made for it to read).
    make_gi();
    // Fog and the sky (P3a): the fog variants of the stock mesh shaders (one more uniform block, in the slot custom
    // parameters have elsewhere), the sky pass's shaders, the panorama pass of the sky's image-based light. Each its
    // own try: a device without them draws as before (said once when a scene asks).
    try {
        // (One sampler more than the plain variants: the fog volume's sums, uFogVolume.)
        _mesh_fog_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_fog.frag.spv",
                                                    /*uniform_buffers=*/3, /*samplers=*/11);
        if (_mesh_velocity_shader) {
            _mesh_velocity_fog_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_velocity_fog.frag.spv",
                                         /*uniform_buffers=*/3, /*samplers=*/11);
        }
        // What uFogVolume reads without a volume (never sampled then: the fog block's view.w is 0).
        _no_fog_volume =
            _device->create_volume(1, 1, 1, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTUREUSAGE_SAMPLER);
        _fog_available = true;
    } catch (const std::exception& e) {
        KIN_LOG_INFO_F("render", "3D: fog not available", (LogFields{{.name = "reason", .value = e.what()}}));
    }
    try {
        _sky_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "sky.frag.spv",
                                               /*uniform_buffers=*/2, /*samplers=*/1);
        if (_mesh_velocity_shader) {
            _sky_velocity_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                            "sky_velocity.frag.spv", /*uniform_buffers=*/2,
                                                            /*samplers=*/1);
            _sky_velocity_only_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "sky_velocity_only.frag.spv",
                                         /*uniform_buffers=*/1, /*samplers=*/0);
        }
        _sky_available = true;
    } catch (const std::exception& e) {
        KIN_LOG_INFO_F("render", "3D: sky not available", (LogFields{{.name = "reason", .value = e.what()}}));
    }
    // Particles (P3c): billboards from a storage buffer, fogged in the vertex shader; the soft variant reads the
    // pre-pass's depth.
    try {
        _particle_vertex_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle.vert.spv", /*uniform_buffers=*/2,
                                     /*samplers=*/0, /*storage_buffers=*/1);
        _particle_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle.frag.spv",
                                                    /*uniform_buffers=*/1, /*samplers=*/1);
        _particle_reactive_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_reactive.frag.spv", 1, 1);
        _particle_light_vertex =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_light.vert.spv", 3, 0, 1);
        _particle_light_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_light.frag.spv", 1, 1);
        _particle_reactive_light_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_reactive_light.frag.spv", 1, 1);
        _particle_gpu_temporal_vertex =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_gpu_temporal.vert.spv", 4, 0, 3);
        _particle_gpu_vertex =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_gpu.vert.spv", 2, 0, 2);
        _particle_gpu_light =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_gpu_light.vert.spv", 3, 0, 2);
        _particle_gpu_shadow =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_gpu_shadow.vert.spv", 2, 0, 2);
        _particle_order_init = make_compute(
            device.handle(), "particle_order_init.comp.spv",
            {.readonly_buffers = 1, .readwrite_buffers = 1, .readwrite_textures = 0, .threads_x = 256, .threads_y = 1});
        _particle_order_merge =
            make_compute(device.handle(), "particle_order_merge.comp.spv",
                         {.readwrite_buffers = 1, .readwrite_textures = 0, .threads_x = 256, .threads_y = 1});
        _particle_simulate =
            make_compute(device.handle(), "particle_simulate.comp.spv",
                         {.readwrite_buffers = 2, .readwrite_textures = 0, .threads_x = 64, .threads_y = 1});
        _composition_vertex =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_composition.vert.spv", 3, 0, 4);
        _composition_fragment =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_composition.frag.spv", 3, 5, 2);
        _composition_reactive = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                         "particle_composition_reactive.frag.spv", 3, 5, 2);
        _composition_atlas_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_atlas.frag.spv", 1, 1);
        _composition_gather = make_compute(
            device.handle(), "particle_composition_gather.comp.spv",
            {.readonly_buffers = 3, .readwrite_buffers = 2, .readwrite_textures = 0, .threads_x = 64, .threads_y = 1});
        _composition_keys = make_compute(
            device.handle(), "particle_composition_keys.comp.spv",
            {.readonly_buffers = 2, .readwrite_buffers = 1, .readwrite_textures = 0, .threads_x = 256, .threads_y = 1});
        _composition_args = make_compute(
            device.handle(), "particle_composition_args.comp.spv",
            {.readonly_buffers = 2, .readwrite_buffers = 1, .readwrite_textures = 0, .threads_x = 64, .threads_y = 1});
        _capabilities.gpu_particles = _particle_simulate && _particle_order_init && _particle_order_merge &&
                                      _composition_gather && _composition_keys && _composition_args;
        _particles_available = true;
        _capabilities.particles = true;
        try {
            _particle_soft_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                             "particle_soft.frag.spv", /*uniform_buffers=*/1,
                                                             /*samplers=*/2);
            _particle_soft_reactive_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_soft_reactive.frag.spv", 1, 2);
            _particle_soft_light_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_soft_light.frag.spv", 1, 2);
            _particle_soft_reactive_light_shader = GpuShader::from_embedded(
                device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_soft_reactive_light.frag.spv", 1, 2);
            _soft_particles_available = true;
            _capabilities.soft_particles = true;
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: soft particles not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    } catch (const std::exception& e) {
        KIN_LOG_INFO_F("render", "3D: particles not available", (LogFields{{.name = "reason", .value = e.what()}}));
    }
    if (_particles_available && _shadow_format != SDL_GPU_TEXTUREFORMAT_INVALID) {
        try {
            _particle_shadow_vertex =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "particle_shadow.vert.spv", 2, 0, 1);
            _particle_shadow_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_shadow.frag.spv", 3, 5);
            _particle_soft_shadow_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_soft_shadow.frag.spv", 3, 5);
            _particle_reactive_shadow_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                                        "particle_reactive_shadow.frag.spv", 3, 5);
            _particle_soft_reactive_shadow_shader = GpuShader::from_embedded(
                device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_soft_reactive_shadow.frag.spv", 3, 5);
            _particle_cast_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "particle_cast.frag.spv", 1, 1);
            _capabilities.particle_shadows = true;
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: particle shadows not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    try {
        // The camera's lens, film and grade (CameraEffects3D): the output's variant with them (two LUTs and the
        // adapted exposure's buffer, always bound).
        _post._output_effects_shader =
            GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "view_output_effects.frag.spv",
                                     /*uniform_buffers=*/1, /*samplers=*/4, /*storage_buffers=*/1);
    } catch (const std::exception& e) {
        KIN_LOG_INFO_F("render", "3D: the camera's lens, film and grade not available",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    try {
        _post._output_dither_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                               "view_output_dither.frag.spv", /*uniform_buffers=*/1,
                                                               /*samplers=*/2);
        _sky_env_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "sky_env.frag.spv",
                                                   /*uniform_buffers=*/1, /*samplers=*/0);
    } catch (const std::exception& e) {
        KIN_LOG_INFO_F("render", "3D: image-based light from the sky not available",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    // The cluster cut in compute (Scene3D::debug.gpu_culling): four compute pipelines over storage buffers, and buffers
    // that are storage and index or indirect arguments at once. Unsupported devices use the CPU cut.
    {
        {
            _gc_cull = make_compute(handle, "cluster_cull.comp.spv",
                                    {.readonly_buffers = 3,
                                     .readwrite_buffers = 3,
                                     .readwrite_textures = 0,
                                     .threads_x = 64,
                                     .threads_y = 1});
            _gc_scan = make_compute(handle, "cluster_scan.comp.spv",
                                    {.readonly_buffers = 0,
                                     .readwrite_buffers = 2,
                                     .readwrite_textures = 0,
                                     .threads_x = 256,
                                     .threads_y = 1});
            _gc_args = make_compute(handle, "cluster_args.comp.spv",
                                    {.readonly_buffers = 2,
                                     .readwrite_buffers = 1,
                                     .readwrite_textures = 0,
                                     .threads_x = 64,
                                     .threads_y = 1});
            _gc_gather = make_compute(handle, "cluster_gather.comp.spv",
                                      {.readonly_buffers = 5,
                                       .readwrite_buffers = 2,
                                       .readwrite_textures = 0,
                                       .threads_x = 64,
                                       .threads_y = 1});
            bool usable = _gc_cull && _gc_scan && _gc_args && _gc_gather;
            for (const SDL_GPUBufferUsageFlags usage :
                 {SDL_GPU_BUFFERUSAGE_INDEX | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE,
                  SDL_GPU_BUFFERUSAGE_INDIRECT | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE,
                  SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE,
                  SDL_GPU_BUFFERUSAGE_INDEX | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ,
                  SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ}) {
                const SDL_GPUBufferCreateInfo probe{.usage = usage, .size = 256, .props = 0};
                if (SDL_GPUBuffer* buffer = tracked_create_buffer(handle, &probe)) {
                    tracked_release_buffer(handle, buffer);
                } else {
                    usable = false;
                }
            }
            // The indirect draws carry the copy's slot as the argument's first instance and the vertex shader reads
            // instances[first + gl_InstanceIndex]: Vulkan's gl_InstanceIndex and Metal's instance_id include it,
            // Direct3D 12's SV_InstanceID does not (SDL_GPU promises nothing), so there every clustered copy would
            // take slot 0's transform. The cut stays on the CPU on any other driver.
            const std::string_view driver = device.driver_name();
            if (usable && driver != "vulkan" && driver != "metal") {
                usable = false;
                KIN_LOG_INFO_F("render",
                               "3D: cluster cut in compute off on this driver (its indirect draws' first instance "
                               "does not reach the vertex shader): the CPU cuts",
                               (LogFields{{.name = "driver", .value = std::string{driver}}}));
            }
            _gpu_clusters = usable;
        }
        _capabilities.gpu_driven_clusters = _gpu_clusters;
        // Occlusion culling (Lod3D::occlusion): the cut's second build, and the depth pyramid's two compute shaders
        // over R32F storage textures; it also uses the pre-pass's sampled depth and the point sampler.
        if (_gpu_clusters && _ao_available &&
            SDL_GPUTextureSupportsFormat(handle, hiz_format, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE)) {
            _gc_cull_occ = make_compute(handle, "cluster_cull_occ.comp.spv",
                                        {.samplers = 12,
                                         .readonly_buffers = 5,
                                         .readwrite_buffers = 4,
                                         .readwrite_textures = 0,
                                         .threads_x = 64,
                                         .threads_y = 1});
            _hiz_depth_pipeline = make_compute(handle, "hiz_depth.comp.spv",
                                               {.samplers = 1,
                                                .readonly_buffers = 0,
                                                .readwrite_buffers = 0,
                                                .readwrite_textures = 1,
                                                .threads_x = 8,
                                                .threads_y = 8});
            _hiz_reduce_pipeline = make_compute(handle, "hiz_reduce.comp.spv",
                                                {.samplers = 1,
                                                 .readonly_buffers = 0,
                                                 .readwrite_buffers = 0,
                                                 .readwrite_textures = 4,
                                                 .threads_x = 16,
                                                 .threads_y = 16});
            try {
                if (_gc_cull_occ && _hiz_depth_pipeline && _hiz_reduce_pipeline) {
                    for (GpuTexture& spare : _hiz_spare) {
                        spare = device.create_target(1, 1, hiz_format,
                                                     SDL_GPU_TEXTUREUSAGE_SAMPLER |
                                                         SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
                    }
                    _occlusion_available = true;
                }
            } catch (const std::exception&) {
            }
        }
        _capabilities.occlusion_culling = _occlusion_available;
        if (!_gpu_clusters) {
            KIN_LOG_INFO("render", "3D: cluster cut in compute not available on this device: the CPU cuts");
        }
    }
    {
        // Image-based light: compute filters an environment into mips; sampled
        // by direction, so u wraps and v stops at the poles.
        SDL_GPUSamplerCreateInfo info{};
        info.min_filter = SDL_GPU_FILTER_LINEAR;
        info.mag_filter = SDL_GPU_FILTER_LINEAR;
        info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
        info.max_lod = 1000.0f;
        info.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
        info.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        _environment_sampler = SDL_CreateGPUSampler(handle, &info);
        const std::span<const unsigned char> code = embedded_gpu_shader("env_filter.comp.spv");
        if (!code.empty() &&
            SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                         SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE)) {
            _filter_pipeline = make_compute(handle, "env_filter.comp.spv", {.samplers = 1});
            if (SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                             SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET |
                                                 SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE) &&
                SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                             SDL_GPU_TEXTURETYPE_2D_ARRAY,
                                             SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE))
                _panorama_pipeline = make_compute(handle, "probe_panorama.comp.spv", {.samplers = 1});
        }
        _ssr_pipeline = make_compute(handle, "ssr_trace.comp.spv",
                                     {.samplers = 2, .readwrite_buffers = 1, .readwrite_textures = 0});
        _ssr_pyramid_pipeline = make_compute(handle, "ssr_pyramid.comp.spv",
                                             {.samplers = 1, .readwrite_buffers = 1, .readwrite_textures = 0});
    }
    // Scene3D::clouds: RGBA8 noise volumes written by compute, the walk's RGBA16F and R32F storage pictures.
    try {
        constexpr SDL_GPUTextureUsageFlags usage =
            SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
        if (!SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPU_TEXTURETYPE_3D,
                                          usage) ||
            !SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, SDL_GPU_TEXTURETYPE_2D,
                                          usage) ||
            !SDL_GPUTextureSupportsFormat(handle, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, SDL_GPU_TEXTURETYPE_2D, usage)) {
            throw std::runtime_error("no RGBA8 storage volume or RGBA16F/R32F storage texture");
        }
        _clouds_apply_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "clouds_apply.frag.spv",
                                                        /*uniform_buffers=*/1, /*samplers=*/2);
        _clouds_env_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "clouds_env.frag.spv",
                                                      /*uniform_buffers=*/1, /*samplers=*/3);
        _cloud_noise_pipeline =
            make_compute(handle, "cloud_noise.comp.spv", {.threads_x = 4, .threads_y = 4, .threads_z = 4});
        _cloud_weather_pipeline = make_compute(handle, "cloud_weather.comp.spv", {});
        _clouds_trace_pipeline =
            make_compute(handle, "clouds_trace.comp.spv", {.samplers = 4, .readwrite_textures = 2});
        _clouds_resolve_pipeline =
            make_compute(handle, "clouds_resolve.comp.spv", {.samplers = 4, .readwrite_textures = 2});
        // Their shadow: the map, and its share on what the pre-pass drew (an R8 storage picture: where ambient
        // occlusion's targets can be made).
        _cloud_shadow_pipeline = make_compute(handle, "cloud_shadow.comp.spv", {.samplers = 3});
        _cloud_screen_pipeline = make_compute(handle, "cloud_shadow_screen.comp.spv", {.samplers = 3});
        SDL_GPUSamplerCreateInfo info{};
        info.min_filter = info.mag_filter = SDL_GPU_FILTER_LINEAR;
        info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        info.address_mode_u = info.address_mode_v = info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
        _cloud_sampler = SDL_CreateGPUSampler(handle, &info);
        if (!_cloud_noise_pipeline || !_cloud_weather_pipeline || !_clouds_trace_pipeline ||
            !_clouds_resolve_pipeline || !_cloud_sampler) {
            throw std::runtime_error(std::string{"compute pipelines not made: "} + SDL_GetError());
        }
    } catch (const std::exception& e) {
        KIN_LOG_INFO_F("render", "3D: volumetric clouds not available",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        for (SDL_GPUComputePipeline** p :
             {&_cloud_noise_pipeline, &_clouds_trace_pipeline, &_clouds_resolve_pipeline, &_cloud_shadow_pipeline,
              &_cloud_screen_pipeline, &_cloud_weather_pipeline}) {
            if (*p) {
                SDL_ReleaseGPUComputePipeline(handle, *p);
                *p = nullptr;
            }
        }
    }
    if (_shadow_format != SDL_GPU_TEXTUREFORMAT_INVALID) {
        // Bilinear comparisons: each tap is itself four, softening the edge.
        SDL_GPUSamplerCreateInfo info{};
        info.min_filter = SDL_GPU_FILTER_LINEAR;
        info.mag_filter = SDL_GPU_FILTER_LINEAR;
        info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        info.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        info.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        info.enable_compare = true;
        info.compare_op = SDL_GPU_COMPAREOP_GREATER_OR_EQUAL; // reverse Z: lit where nothing nearer the sun
        _compare_sampler = SDL_CreateGPUSampler(handle, &info);
        try {
            _no_shadow = device.create_target_array(
                1, 1, 1, _shadow_format, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        } catch (const std::exception&) {
            _shadow_format = SDL_GPU_TEXTUREFORMAT_INVALID;
        }
    }
    // Spot lights and the shadows of lights that are not the sun (P3b): the light variants of the stock mesh shaders.
    // They sample two more depth arrays (the dummy `_no_shadow` where there is no map), and global illumination's
    // light on the view (G5; dummies where there is none), so they need the shadow format;
    // absent, and the features off (said once, when a scene asks).
    if (_shadow_format != SDL_GPU_TEXTUREFORMAT_INVALID && _no_shadow) {
        try {
            // (And the light grid's two storage buffers: its lights, its cells and their lists.)
            // (And the area lights' LTC tables and emitters, for their reflections.)
            _mesh_light_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_light.frag.spv",
                                                          /*uniform_buffers=*/3,
                                                          /*samplers=*/15, /*storage_buffers=*/5);
            _mesh_light_fog_shader = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT,
                                                              "mesh_light_fog.frag.spv", /*uniform_buffers=*/4,
                                                              /*samplers=*/16, /*storage_buffers=*/5);
            if (_mesh_velocity_shader) {
                _mesh_velocity_light_shader =
                    GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_velocity_light.frag.spv",
                                             /*uniform_buffers=*/3, /*samplers=*/15, /*storage_buffers=*/5);
                _mesh_velocity_light_fog_shader =
                    GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "mesh_velocity_light_fog.frag.spv",
                                             /*uniform_buffers=*/4, /*samplers=*/16, /*storage_buffers=*/5);
            }
            _lights_available = true;
            // Baked lighting's variants (Scene3D::baked_lighting): the light variants' layout, the bake's pages and
            // probes in the GI's first two samplers; the lightmapped vertex shaders read one more storage buffer.
            try {
                _lightmap_vertex =
                    GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_lightmap.vert.spv", 1, 0, 2);
                if (_retained_enabled)
                    _lightmap_indexed_vertex = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX,
                                                                        "mesh_lightmap_indexed.vert.spv", 1, 0, 3);
                if (_mesh_velocity_shader)
                    _velocity_lightmap_vertex = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX,
                                                                         "mesh_velocity_lightmap.vert.spv", 1, 0, 3);
                const std::array<const char*, 4> baked{"mesh_baked.frag.spv", "mesh_baked_fog.frag.spv",
                                                       "mesh_velocity_baked.frag.spv",
                                                       "mesh_velocity_baked_fog.frag.spv"};
                for (u32 i = 0; i < 4; ++i) {
                    if (i >= 2 && !_mesh_velocity_light_shader)
                        continue;
                    // (Six storage buffers: the light variants' five and the copies' probe light, KinProbeCopies.)
                    _baked_fragments[i] = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, baked[i],
                                                                   3 + (i & 1), 15 + (i & 1), 6);
                }
                auto none = std::make_shared<GpuBakedLighting3D>();
                const std::array<u16, 4> black{};
                const std::array<u16, 24> black6{};
                none->pages = device.create_half_texture(1, 1, 1, false, black);
                none->probes = device.create_half_texture(1, 1, 6, true, black6);
                const std::array<f32, 8> nowhere{0, 0, 0, 0, -1, 0, 0, 0};
                none->placements =
                    device.create_buffer(SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, nowhere.data(), sizeof(nowhere));
                _no_baked_lighting = std::move(none);
                // The copies' probe light (probe_copies.comp) and a buffer with none in it (cover -1).
                std::array<f32, 16> no_copy;
                no_copy.fill(-1.0f);
                _probe_copy_dummy = std::make_shared<GpuBuffer>(
                    device.create_buffer(SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, no_copy.data(), sizeof(no_copy)));
                _probe_copy_pipeline = make_compute(handle, "probe_copies.comp.spv",
                                                    {.samplers = 1,
                                                     .readonly_buffers = 1,
                                                     .readwrite_buffers = 1,
                                                     .readwrite_textures = 0,
                                                     .threads_x = 64,
                                                     .threads_y = 1});
                _baked_available = true;
            } catch (const std::exception& e) {
                KIN_LOG_WARN_F("render", "3D: baked lighting unavailable",
                               (LogFields{{.name = "reason", .value = e.what()}}));
            }
            // Temporal anti-aliasing over retained tables (each row's matrix of the frame before after the visible
            // rows' indices): all of these, or TAA streams every copy as before.
            if (_retained_enabled && _mesh_velocity_light_shader && _prepass_velocity_vertex_shader &&
                _draw_materials_available) {
                try {
                    _velocity_indexed_vertex = GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_VERTEX,
                                                                        "mesh_velocity_indexed.vert.spv", 1, 0, 3);
                    _draw_material_velocity_vertex = GpuShader::from_embedded(
                        device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_material_velocity.vert.spv", 1, 0, 3);
                    _prepass_velocity_indexed_vertex = GpuShader::from_embedded(
                        device, SDL_GPU_SHADERSTAGE_VERTEX, "prepass_velocity_indexed.vert.spv", 1, 0, 3);
                    if (_baked_available)
                        _velocity_lightmap_indexed_vertex = GpuShader::from_embedded(
                            device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_velocity_lightmap_indexed.vert.spv", 1, 0, 4);
                    const std::array<const char*, 4> names{"mesh_material_opaque_velocity.frag.spv",
                                                           "mesh_material_opaque_velocity_fog.frag.spv",
                                                           "mesh_material_opaque_velocity_light.frag.spv",
                                                           "mesh_material_opaque_velocity_light_fog.frag.spv"};
                    for (u32 i = 0; i < names.size(); ++i) // (mesh_material_opaque*.frag's resources)
                        _opaque_material_velocity_fragments[i] = GpuShader::from_embedded(
                            device, SDL_GPU_SHADERSTAGE_FRAGMENT, names[i], 2 + u32(i & 1) + u32(i >= 2),
                            (i >= 2 ? 15 : 10) + u32(i & 1), i >= 2 ? 6 : 1);
                    _taa_retained_available = true;
                } catch (const std::exception& e) {
                    KIN_LOG_WARN_F("render", "3D: retained instances under temporal anti-aliasing unavailable",
                                   (LogFields{{.name = "reason", .value = e.what()}}));
                }
            }
            // Merged draws with baked lighting (mesh_material_lightmap*.vert, mesh_material_opaque*_baked*.frag).
            if (_baked_available && _draw_materials_available && _taa_retained_available) {
                try {
                    _draw_material_lightmap_vertex = GpuShader::from_embedded(
                        device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_material_lightmap.vert.spv", 1, 0, 3);
                    _draw_material_velocity_lightmap_vertex = GpuShader::from_embedded(
                        device, SDL_GPU_SHADERSTAGE_VERTEX, "mesh_material_velocity_lightmap.vert.spv", 1, 0, 4);
                    const std::array<const char*, 4> names{"mesh_material_opaque_baked.frag.spv",
                                                           "mesh_material_opaque_baked_fog.frag.spv",
                                                           "mesh_material_opaque_velocity_baked.frag.spv",
                                                           "mesh_material_opaque_velocity_baked_fog.frag.spv"};
                    for (u32 i = 0; i < names.size(); ++i) // (mesh_material_opaque_light*.frag's resources)
                        _opaque_material_baked_fragments[i] = GpuShader::from_embedded(
                            device, SDL_GPU_SHADERSTAGE_FRAGMENT, names[i], 3 + (i & 1), 15 + (i & 1), 7);
                    _baked_materials_available = true;
                } catch (const std::exception& e) {
                    KIN_LOG_WARN_F("render", "3D: merged draws with baked lighting unavailable",
                                   (LogFields{{.name = "reason", .value = e.what()}}));
                }
            }
            // What the light variants bind where they read nothing: no screen-space reflections (their last storage
            // buffer) and no reflection array (binding 6, a 2D array: a one-layer white one, never a 2D texture).
            _ssr_dummy = std::make_shared<GpuBuffer>(
                _device->create_buffer(SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, nullptr, 64));
            if (!_white_maps) {
                static constexpr u8 white[4] = {255, 255, 255, 255};
                const u8* const layer = white;
                _white_maps = create_map_array({1, 1}, {&layer, 1});
            }
            _capabilities.local_shadows = true;
            _capabilities.max_point_lights = _capabilities.max_spot_lights = max_grid_lights;
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: spot lights and local shadows not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
    _capabilities.surface_pass = _depth_format == SDL_GPU_TEXTUREFORMAT_D32_FLOAT && _vertex_shader && _fragment_shader;
    _capabilities.sun_shadow_pass =
        _shadow_format == SDL_GPU_TEXTUREFORMAT_D32_FLOAT && _shadow_shader && _shadow_vertex_shader;
    _capabilities.local_shadow_pass = _capabilities.sun_shadow_pass && _lights_available;
    _capabilities.material_inputs = bool(_vertex_shader && _fragment_shader);
    _capabilities.surface_stages = _capabilities.surface_pass;
    _capabilities.surface_particles = _capabilities.surface_pass && _particles_available;
    _capabilities.surface_soft_particles = _capabilities.surface_particles && _soft_particles_available;
    _capabilities.bloom_pass =
        _post._bloom_shader &&
        SDL_GPUTextureSupportsFormat(_device->handle(), hdr_format, SDL_GPU_TEXTURETYPE_2D,
                                     SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
    _capabilities.output_pass =
        _post._output_shader && SDL_GPUTextureSupportsFormat(_device->handle(), hdr_format, SDL_GPU_TEXTURETYPE_2D,
                                                             SDL_GPU_TEXTUREUSAGE_SAMPLER);
    _capabilities.custom_bloom = _capabilities.bloom_pass && _capabilities.output_pass;
    _capabilities.camera_filter = _ao_available && _capabilities.output_pass && _capabilities.bloom_pass;
    // ViewOptions3D::auto_exposure: the metering's two compute pipelines and the output's variants that read it.
    if (_capabilities.output_pass) {
        try {
            _post._output_auto_shader =
                GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "view_output_auto.frag.spv",
                                         /*uniform_buffers=*/1, /*samplers=*/2, /*storage_buffers=*/1);
            if (_post._output_dither_shader)
                _post._output_dither_auto_shader =
                    GpuShader::from_embedded(device, SDL_GPU_SHADERSTAGE_FRAGMENT, "view_output_dither_auto.frag.spv",
                                             /*uniform_buffers=*/1, /*samplers=*/2, /*storage_buffers=*/1);
            _post._exposure_histogram_pipeline = make_compute(
                handle, "exposure_histogram.comp.spv",
                {.samplers = 1, .readwrite_buffers = 1, .readwrite_textures = 0, .threads_x = 16, .threads_y = 16});
            _post._exposure_adapt_pipeline =
                make_compute(handle, "exposure_adapt.comp.spv",
                             {.readwrite_buffers = 1, .readwrite_textures = 0, .threads_x = 128, .threads_y = 1});
            _capabilities.auto_exposure =
                _post._output_auto_shader && _post._exposure_histogram_pipeline && _post._exposure_adapt_pipeline;
        } catch (const std::exception& e) {
            KIN_LOG_INFO_F("render", "3D: auto exposure not available",
                           (LogFields{{.name = "reason", .value = e.what()}}));
        }
    }
}

GpuRenderer3D::~GpuRenderer3D() {
    if (_particle_simulate)
        SDL_ReleaseGPUComputePipeline(_device->handle(), _particle_simulate);
    if (_particle_order_init)
        SDL_ReleaseGPUComputePipeline(_device->handle(), _particle_order_init);
    if (_particle_order_merge)
        SDL_ReleaseGPUComputePipeline(_device->handle(), _particle_order_merge);
    for (auto* pipeline : {_composition_gather, _composition_keys, _composition_args})
        if (pipeline)
            SDL_ReleaseGPUComputePipeline(_device->handle(), pipeline);
    release_gi_pipelines();
    if (_compare_sampler) {
        SDL_ReleaseGPUSampler(_device->handle(), _compare_sampler);
    }
    if (_environment_sampler) {
        SDL_ReleaseGPUSampler(_device->handle(), _environment_sampler);
    }
    for (SDL_GPUComputePipeline* compute : {_probe_copy_pipeline,
                                            _filter_pipeline,
                                            _panorama_pipeline,
                                            _ssr_pipeline,
                                            _ssr_pyramid_pipeline,
                                            _ao_blur_chain_pipeline,
                                            _ao_blur_both_chain_pipeline,
                                            _gtao_pipeline,
                                            _gtao_chain_pipeline,
                                            _ao_chain_pipeline,
                                            _ao_blur_pipeline,
                                            _ao_blur_both_pipeline,
                                            _ao_upsample_pipeline,
                                            _contact_pipeline,
                                            _contact_blur_pipeline,
                                            _contact_blur_chain_pipeline,
                                            _fog_sun_pipeline,
                                            _taa_pipeline,
                                            _taau_pipeline,
                                            _taau_output_pipeline,
                                            _blur_prepare_pipeline,
                                            _blur_tiles_pipeline,
                                            _blur_neighbours_pipeline,
                                            _blur_gather_pipeline,
                                            _dof_focus_pipeline,
                                            _dof_prepare_pipeline,
                                            _dof_tiles_pipeline,
                                            _dof_spread_pipeline,
                                            _dof_gather_pipeline,
                                            _dof_combine_pipeline,
                                            _post._glow_down_pipeline,
                                            _post._glow_up_pipeline,
                                            _post._glow_flare_pipeline,
                                            _post._glow_streak_pipeline,
                                            _post._glow_compose_pipeline,
                                            _sss_scatter_pipeline,
                                            _gc_cull,
                                            _gc_scan,
                                            _gc_args,
                                            _gc_gather,
                                            _gc_cull_occ,
                                            _hiz_depth_pipeline,
                                            _hiz_reduce_pipeline,
                                            _post._exposure_histogram_pipeline,
                                            _post._exposure_adapt_pipeline,
                                            _morph_pipeline}) {
        if (compute) {
            SDL_ReleaseGPUComputePipeline(_device->handle(), compute);
        }
    }
    for (SDL_GPUComputePipeline* compute :
         {_fog_volume_pipeline, _fog_volume_integrate_pipeline, _fog_volume_depth_pipeline, _cloud_noise_pipeline,
          _clouds_trace_pipeline, _clouds_resolve_pipeline, _cloud_shadow_pipeline, _cloud_screen_pipeline,
          _cloud_weather_pipeline}) {
        if (compute) {
            SDL_ReleaseGPUComputePipeline(_device->handle(), compute);
        }
    }
    if (_cloud_sampler) {
        SDL_ReleaseGPUSampler(_device->handle(), _cloud_sampler);
    }
    if (_point_sampler) {
        SDL_ReleaseGPUSampler(_device->handle(), _point_sampler);
    }
    for (const auto& [key, sampler] : _samplers) {
        if (sampler) {
            SDL_ReleaseGPUSampler(_device->handle(), sampler);
        }
    }
}

SDL_GPUSampler* GpuRenderer3D::sampler_for(const GpuTextureBackend& texture, Wrap3D u, Wrap3D v,
                                           std::optional<TextureSampler3D> explicit_sampler) {
    auto sampling = explicit_sampler.value_or(legacy_sampler3d(texture.scale_mode(), u, v));
    if (!texture.mipmapped())
        sampling.mip = MipFilter3D::None;
    const bool filtered_mips = sampling.mip != MipFilter3D::None && sampling.min == TextureFilter3D::Linear &&
                               sampling.mag == TextureFilter3D::Linear;
    const u32 anisotropy = filtered_mips ? _anisotropy : 1;
    const i32 bias = filtered_mips ? _lod_bias : 0;
    const u32 key = u32(sampling.wrap_u) | u32(sampling.wrap_v) << 2 | u32(sampling.min) << 4 | u32(sampling.mag) << 5 |
                    u32(sampling.mip) << 6 | anisotropy << 8 | u32(bias + 64) << 13;
    if (const auto found = _samplers.find(key); found != _samplers.end()) {
        return found->second ? found->second : _owner->sampler_for(texture);
    }
    const auto mode = [](Wrap3D wrap) {
        return wrap == Wrap3D::Repeat   ? SDL_GPU_SAMPLERADDRESSMODE_REPEAT
               : wrap == Wrap3D::Mirror ? SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT
                                        : SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    };
    SDL_GPUSamplerCreateInfo info{};
    info.address_mode_u = mode(sampling.wrap_u);
    info.address_mode_v = mode(sampling.wrap_v);
    info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    info.min_filter = sampling.min == TextureFilter3D::Nearest ? SDL_GPU_FILTER_NEAREST : SDL_GPU_FILTER_LINEAR;
    info.mag_filter = sampling.mag == TextureFilter3D::Nearest ? SDL_GPU_FILTER_NEAREST : SDL_GPU_FILTER_LINEAR;
    info.mipmap_mode =
        sampling.mip == MipFilter3D::Linear ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR : SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    info.max_lod = sampling.mip == MipFilter3D::None ? 0.0f : 1000.0f;
    info.enable_anisotropy = anisotropy > 1;
    info.max_anisotropy = static_cast<f32>(anisotropy);
    info.mip_lod_bias = static_cast<f32>(bias) / 16.0f;
    SDL_GPUSampler* sampler = SDL_CreateGPUSampler(_device->handle(), &info);
    _samplers.emplace(key, sampler);
    return sampler ? sampler : _owner->sampler_for(texture);
}

u32 GpuRenderer3D::usable_samples(u32 wanted, SDL_GPUTextureFormat format) const {
    for (const u32 samples : {8u, 4u, 2u}) {
        if (samples <= wanted && SDL_GPUTextureSupportsSampleCount(_device->handle(), format, sample_count(samples)) &&
            SDL_GPUTextureSupportsSampleCount(_device->handle(), _depth_format, sample_count(samples))) {
            return samples;
        }
    }
    return 1;
}

const GpuSurfaceShader3D* GpuRenderer3D::cutout_surface(const Material3D& material) {
    if (material.blend != Blend3D::Mask || material.shader.backend())
        return nullptr;
    const auto* surface = dynamic_cast<const GpuSurfaceShader3D*>(material.surface.backend().get());
    return surface && surface->masks() ? surface : nullptr;
}

const GpuSurfaceShader3D* GpuRenderer3D::moving_surface(const Material3D& material) {
    if (material.shader.backend())
        return nullptr;
    const auto* surface = dynamic_cast<const GpuSurfaceShader3D*>(material.surface.backend().get());
    return surface && surface->offsets() ? surface : nullptr;
}

const GpuSurfaceShader3D* GpuRenderer3D::shadow_surface(const Material3D& material, bool skinned) {
    const auto* moving = skinned ? nullptr : moving_surface(material);
    return moving ? moving : cutout_surface(material);
}

std::array<const ITextureBackend*, 6> GpuRenderer3D::surface_maps(const Material3D& m) {
    return {m.texture.backend().get(),   m.metallic_roughness.backend().get(), m.normal.backend().get(),
            m.occlusion.backend().get(), m.emissive_texture.backend().get(),   m.graph_maps.backend().get()};
}

f32 GpuRenderer3D::shadow_time(const Scene3D& scene, const Material3D& material) {
    // (A surface that does not read the time in what it casts by: the same shadow whatever the clock says.)
    return material.surface.traits().time ? scene.time : 0.0f;
}

void GpuRenderer3D::bind_offset(SDL_GPUCommandBuffer* commands, SDL_GPURenderPass* pass, const Material3D& material,
                                bool skinned) {
    if (skinned || !moving_surface(material))
        return;
    struct {
        f32 surface[surface_param_count3d], time[4], eye[4], forward[4], flags[4], uv[4];
    } u{};
    std::memcpy(u.surface, material.shader_params.data(), sizeof(u.surface));
    u.time[0] = _offset_time[0];
    u.time[1] = _offset_time[1];
    u.eye[0] = _offset_eye.x, u.eye[1] = _offset_eye.y, u.eye[2] = _offset_eye.z;
    u.forward[0] = _offset_forward.x, u.forward[1] = _offset_forward.y, u.forward[2] = _offset_forward.z;
    u.flags[1] = _owner->_color_texture_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM ? 1.0f : 0.0f;
    u.uv[0] = material.uv_scale.x, u.uv[1] = material.uv_scale.y;
    u.uv[2] = material.uv_offset.x, u.uv[3] = material.uv_offset.y;
    SDL_PushGPUVertexUniformData(commands, 1, &u, sizeof(u));
    const Texture& maps = material.graph_maps ? material.graph_maps : _white_maps;
    if (material.graph_maps)
        _owner->retain(material.graph_maps);
    const std::array<SDL_GPUTextureSamplerBinding, 6> samplers{
        texture_binding(material.texture, material.wrap_u, material.wrap_v, material.texture_samplers[0]),
        texture_binding(material.metallic_roughness, material.wrap_u, material.wrap_v, material.texture_samplers[1]),
        texture_binding(material.normal, material.wrap_u, material.wrap_v, material.texture_samplers[2]),
        texture_binding(material.occlusion, material.wrap_u, material.wrap_v, material.texture_samplers[3]),
        texture_binding(material.emissive_texture, material.wrap_u, material.wrap_v, material.texture_samplers[4]),
        texture_binding(maps, Wrap3D::Repeat, Wrap3D::Repeat, TextureSampler3D{})};
    SDL_BindGPUVertexSamplers(pass, 0, samplers.data(), u32(samplers.size()));
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::geometry_pipeline(SDL_GPUTextureFormat depth, bool cull, bool mask,
                                                          bool skinned, bool indexed,
                                                          const GpuSurfaceShader3D* surface) const {
    if (skinned && !_skinning_available)
        return nullptr;
    const bool moves = surface && surface->offsets() && !skinned;
    return _owner->_pipelines.get(GpuPipelineKey{
        .vertex =
            moves ? surface->vertex(indexed ? SurfaceVariant3D::VertexPrepassIndexed : SurfaceVariant3D::VertexPrepass)
            : indexed ? _indexed_prepass_vertex.handle()
            : skinned ? _prepass_skinned_vertex_shader.handle()
                      : _prepass_vertex_shader.handle(),
        .fragment = mask && surface && surface->masks() ? surface->mask(SurfaceVariant3D::PrepassMask)
                                                        : (mask ? _prepass_mask_shader : _prepass_shader).handle(),
        .blend = GpuBlendMode::Replace,
        .format = ao_normal_format,
        .layout = skinned ? GpuVertexLayout::SkinnedMeshVertices : GpuVertexLayout::MeshVertices,
        .depth_stencil = depth,
        .depth = GpuDepthTest::TestWrite,
        .cull = cull ? GpuCull::Back : GpuCull::None});
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::pipeline(SDL_GPUTextureFormat format, u32 samples, bool cull, Pass pass,
                                                 bool mask, SDL_GPUShader* custom, bool velocity, bool skinned,
                                                 bool fog, bool lights, Unlit unlit, bool indexed,
                                                 const GpuSurfaceShader3D* surface, bool compact_shadow,
                                                 BakedVariant baked) const {
    if (skinned && !_skinning_available) {
        return nullptr;
    }
    const GpuVertexLayout layout = skinned ? GpuVertexLayout::SkinnedMeshVertices : GpuVertexLayout::MeshVertices;
    // A moving surface's own vertex variants (World Position Offset), in every pass that places its vertices.
    const bool moves = surface && surface->offsets() && !skinned && !custom && unlit == Unlit::Off;

    if (pass == Pass::Reactive || pass == Pass::ReactiveWire) {
        const bool wire = pass == Pass::ReactiveWire;
        return _owner->_pipelines.get(GpuPipelineKey{
            .vertex = moves ? surface->vertex(SurfaceVariant3D::VertexMeshVelocity)
                            : (skinned ? _mesh_skinned_velocity_vertex_shader : _mesh_velocity_vertex_shader).handle(),
            .fragment = _reactive_shader.handle(),
            .blend = GpuBlendMode::Replace,
            .format = hdr_format,
            .layout = layout,
            .depth_stencil = _depth_format,
            .depth = GpuDepthTest::Test,
            .cull = cull && !wire ? GpuCull::Back : GpuCull::None,
            .wireframe = wire,
            .depth_bias = wire,
            .write_mask = SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_B | SDL_GPU_COLORCOMPONENT_A});
    }

    if (pass == Pass::Shadow || pass == Pass::UnclippedSunShadow) {
        // A closed mesh's back faces are behind its front ones from the sun
        // too: culled, the map is the same for half the triangles. Double-sided
        // (thin, open) meshes cast with both. shadow.vert places the vertices
        // and does nothing else; a cut-out's also carry its UV and alpha to the
        // fragment shader that discards.
        SDL_GPUShader* vertex =
            moves     ? surface->vertex(mask ? SurfaceVariant3D::VertexShadowMask : SurfaceVariant3D::VertexShadow)
            : skinned ? (mask ? _shadow_mask_skinned_vertex_shader : _shadow_skinned_vertex_shader).handle()
                      : (mask ? _shadow_mask_vertex_shader : _shadow_vertex_shader).handle();
        GpuPipelineKey key{
            .vertex = vertex,
            .fragment = mask && surface && surface->masks() ? surface->mask(SurfaceVariant3D::ShadowMask)
                                                            : (mask ? _shadow_mask_shader : _shadow_shader).handle(),
            .blend = GpuBlendMode::Replace,
            .layout = compact_shadow && !mask && !skinned && !surface ? GpuVertexLayout::ShadowPositions : layout,
            .depth_stencil = _shadow_format,
            .depth = GpuDepthTest::TestWrite,
            .cull = cull ? GpuCull::Back : GpuCull::None,
            .depth_only = true};
        if (pass == Pass::UnclippedSunShadow) {
            key.vertex = (mask ? _sun_mask_unclipped_vertex_shader : _sun_unclipped_vertex_shader).handle();
            if (auto* unclipped = _owner->_pipelines.get(key))
                return unclipped;
            key.vertex = vertex;
        }
        return _owner->_pipelines.get(key);
    }
    if (pass == Pass::Occluder) {
        // Lod3D::occlusion's depth of the frame's opaque meshes, when no pre-pass draws one: the shadow pass's shaders
        // (a cut-out's discard included) into the single-sample depth the pyramid is built from.
        return _owner->_pipelines.get(GpuPipelineKey{
            .vertex = moves
                          ? surface->vertex(mask ? SurfaceVariant3D::VertexShadowMask : SurfaceVariant3D::VertexShadow)
                      : skinned ? (mask ? _shadow_mask_skinned_vertex_shader : _shadow_skinned_vertex_shader).handle()
                                : (mask ? _shadow_mask_vertex_shader : _shadow_vertex_shader).handle(),
            .fragment = mask && surface && surface->masks() ? surface->mask(SurfaceVariant3D::ShadowMask)
                                                            : (mask ? _shadow_mask_shader : _shadow_shader).handle(),
            .blend = GpuBlendMode::Replace,
            .layout = layout,
            .depth_stencil = _ao_depth_format,
            .depth = GpuDepthTest::TestWrite,
            .cull = cull ? GpuCull::Back : GpuCull::None,
            .depth_only = true});
    }
    if (pass == Pass::Prepass)
        return geometry_pipeline(_ao_depth_format, cull, mask, skinned, indexed, surface);
    if (pass == Pass::Pick || pass == Pass::Visibility) {
        // The pick fragment shaders read vWorld and vId, which mesh.vert and mesh_skinned.vert both write.
        return _owner->_pipelines.get(GpuPipelineKey{
            .vertex =
                moves ? surface->vertex(indexed ? SurfaceVariant3D::VertexMeshIndexed : SurfaceVariant3D::VertexMesh)
                : indexed ? _indexed_vertex.handle()
                : skinned ? _mesh_skinned_vertex_shader.handle()
                          : _vertex_shader.handle(),
            .fragment = mask && surface && surface->masks()
                            ? surface->mask(pass == Pass::Visibility ? SurfaceVariant3D::VisibilityMask
                                                                     : SurfaceVariant3D::PickMask)
                            : (pass == Pass::Visibility ? (mask ? _visibility_mask_shader : _visibility_shader)
                                                        : (mask ? _pick_mask_shader : _pick_shader))
                                  .handle(),
            .blend = GpuBlendMode::Replace,
            .format = pass == Pass::Visibility ? format : pick_format,
            .layout = layout,
            .depth_stencil = pass == Pass::Visibility ? SDL_GPU_TEXTUREFORMAT_D32_FLOAT : _depth_format,
            .depth = GpuDepthTest::TestWrite,
            .cull = cull ? GpuCull::Back : GpuCull::None});
    }
    // Opaque: written over what is there, alpha and all; transparent: blended,
    // tested against the depth but not writing it; wireframes over the faces.
    const GpuBlendMode blend = pass == Pass::Opaque || pass == Pass::Wire ? GpuBlendMode::Replace
                               : pass == Pass::Alpha                      ? GpuBlendMode::Premultiplied
                                                                          : GpuBlendMode::PremultipliedAdditive;
    // With the velocity target, the stock shaders write it (an opaque mesh) or the pipeline masks it; a custom shader
    // writes nothing there, so its draws are masked too (a frame with an opaque custom shader has its pre-pass
    // instead).
    SDL_GPUShader* vertex =
        moves     ? surface->vertex(velocity  ? SurfaceVariant3D::VertexMeshVelocity
                                    : indexed ? SurfaceVariant3D::VertexMeshIndexed
                                              : SurfaceVariant3D::VertexMesh)
        : skinned ? (velocity && !custom ? _mesh_skinned_velocity_vertex_shader : _mesh_skinned_vertex_shader).handle()
        : velocity && !custom ? (indexed ? _velocity_indexed_vertex : _mesh_velocity_vertex_shader).handle()
        : indexed             ? _indexed_vertex.handle()
                              : _vertex_shader.handle();
    // (A retained table's copies under TAA: never a surface that moves its vertices, taa_retainable.)
    if (moves && velocity && indexed)
        return nullptr;
    // The fog's variants (P3a): only for a stock shader, and only where they were made.
    const bool fogged = fog && !custom && _fog_available && (!velocity || _mesh_velocity_fog_shader);
    // The light variants (P3b), likewise (they have their own fog variants).
    const bool lit = lights && !custom && _lights_available && (!velocity || _mesh_velocity_light_shader);
    SDL_GPUShader* fragment = custom    ? custom
                              : surface ? surface->variants[4 * u32(velocity) + 2 * u32(lit) + u32(fogged)].handle()
                              : velocity
                                  ? (lit ? (fogged ? _mesh_velocity_light_fog_shader : _mesh_velocity_light_shader)
                                         : (fogged ? _mesh_velocity_fog_shader : _mesh_velocity_shader))
                                        .handle()
                                  : (lit ? (fogged ? _mesh_light_fog_shader : _mesh_light_shader)
                                         : (fogged ? _mesh_fog_shader : _fragment_shader))
                                        .handle();
    GpuVertexLayout main_layout = layout;
    // A custom shader reading the bake (KIN_BAKED_LIGHT): its lightmapped copies with the lightmap UVs' stream.
    if (baked == BakedVariant::Lightmap && custom && unlit == Unlit::Off && !skinned) {
        const GpuShader& lightmap_vertex = indexed ? _lightmap_indexed_vertex : _lightmap_vertex;
        if (lightmap_vertex) {
            vertex = lightmap_vertex.handle();
            main_layout = GpuVertexLayout::LightmappedMeshVertices;
        }
    }
    // Baked lighting (Scene3D::baked_lighting): a stock lit material's light variant reading the bake; a lightmapped
    // mesh's with the lightmap UVs' stream (not skinned, not moved by a surface: those read the probes).
    if (baked != BakedVariant::Off && lit && !custom && unlit == Unlit::Off && _baked_available) {
        const GpuShader& lightmap_vertex =
            velocity  ? (indexed ? _velocity_lightmap_indexed_vertex : _velocity_lightmap_vertex)
            : indexed ? _lightmap_indexed_vertex
                      : _lightmap_vertex;
        // (A surface's own baked variants; one that moves its vertices keeps its vertex variant and reads the probes.)
        const bool lightmap = baked == BakedVariant::Lightmap && !skinned && !moves && bool(lightmap_vertex);
        const u32 v = u32(fogged) + 2 * u32(velocity);
        const GpuShader& f = surface ? surface->variants[surface_baked_variant3d + v] : _baked_fragments[v];
        if (f) {
            fragment = f.handle();
            if (lightmap) {
                vertex = lightmap_vertex.handle();
                main_layout = GpuVertexLayout::LightmappedMeshVertices;
            }
        }
    }

    if (unlit != Unlit::Off) {
        vertex = (indexed ? (unlit == Unlit::Textured ? _indexed_unlit_textured_vertex : _indexed_unlit_vertex)
                          : (unlit == Unlit::Textured ? _unlit_textured_vertex_shader : _unlit_vertex_shader))
                     .handle();
        fragment = (unlit == Unlit::Textured ? (mask ? _unlit_textured_mask_shader : _unlit_textured_shader)
                                             : (mask ? _unlit_mask_shader : _unlit_shader))
                       .handle();
    }
    return _owner->_pipelines.get(
        GpuPipelineKey{.vertex = vertex,
                       .fragment = fragment,
                       .blend = blend,
                       .format = format,
                       .layout = main_layout,
                       .depth_stencil = _depth_format,
                       .depth = pass == Pass::Opaque ? GpuDepthTest::TestWrite : GpuDepthTest::Test,
                       .cull = cull && pass != Pass::Wire ? GpuCull::Back : GpuCull::None,
                       .samples = sample_count(samples),
                       .wireframe = pass == Pass::Wire,
                       .depth_bias = pass == Pass::Wire,
                       .extra_format = velocity ? hdr_format : SDL_GPU_TEXTUREFORMAT_INVALID,
                       .extra_write = velocity && pass == Pass::Opaque && !custom});
}

GpuRenderer3D::MaterialPipeline GpuRenderer3D::material_pipeline(const Material3D& material, bool skinned, bool taa,
                                                                 bool velocity, bool fog, const GpuMesh3D* mesh) const {
    const auto* custom = dynamic_cast<const GpuMaterialShader3D*>(material.shader.backend().get());
    // A surface shader stands in for the stock shaders (never for a custom one), the unlit ones included.
    const auto* surface = custom ? nullptr : dynamic_cast<const GpuSurfaceShader3D*>(material.surface.backend().get());
    const bool general_emission =
        material.emits_light() && (material.emission_mode == EmissionMode3D::Independent || material.emissive_texture);
    // (The unlit shaders read the base map as the UV has it: a material that moves it takes the stock ones.)
    const Unlit unlit = _unlit_available && (material.unlit || material.wireframe) && !general_emission && !custom &&
                                !surface && material.uv_identity() && !skinned && !taa && !velocity && !fog
                            ? (material.texture ? Unlit::Textured : Unlit::Colour)
                            : Unlit::Off;
    const auto* base = dynamic_cast<const GpuTextureBackend*>(material.texture.backend().get());
    const bool normalized_alpha =
        !material.texture || (base && (base->texture().format() == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM ||
                                       base->texture().format() == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM_SRGB));
    // Opaque cutoff is zero. Constant vertex alpha prevents negative extrapolation
    // at MSAA pixel centers; normalized textures cannot introduce negative alpha.
    // Mutable vertices, float textures and arbitrary surface code retain discard.
    const bool opaque_depth = material.blend == Blend3D::Opaque && !custom && !surface && mesh && !mesh->dynamic &&
                              mesh->constant_vertex_alpha && normalized_alpha;
    return {custom, unlit, !material.double_sided, material.blend == Blend3D::Mask, opaque_depth, pass_of(material),
            surface};
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::pipeline(const MeshPipelineRequest& request) const {
    const auto& m = request.material;
    if (request.materials) {
        if (!_draw_materials_available || (m.surface && !m.surface->merges()))
            return nullptr;
        const u32 variant = u32(request.fog) + 2 * u32(request.lights);
        if (request.baked != BakedVariant::Off) {
            // With the bake: the discard-free opaque stock variants only (the others' copies are drawn one by one), the
            // lightmapped copies' with the lightmap UVs' stream.
            if (!_baked_materials_available || m.surface || !m.opaque_depth)
                return nullptr;
            const bool lightmap = request.baked == BakedVariant::Lightmap;
            const GpuShader& vertex =
                lightmap ? (request.velocity ? _draw_material_velocity_lightmap_vertex : _draw_material_lightmap_vertex)
                         : (request.velocity ? _draw_material_velocity_vertex : _draw_material_vertex);
            return _owner->_pipelines.get(GpuPipelineKey{
                .vertex = vertex.handle(),
                .fragment = _opaque_material_baked_fragments[u32(request.fog) + 2 * u32(request.velocity)].handle(),
                .blend = GpuBlendMode::Replace,
                .format = request.format,
                .layout = lightmap ? GpuVertexLayout::LightmappedMeshVertices : GpuVertexLayout::MeshVertices,
                .depth_stencil = _depth_format,
                .depth = GpuDepthTest::TestWrite,
                .cull = m.cull ? GpuCull::Back : GpuCull::None,
                .samples = sample_count(request.samples),
                .extra_format = request.velocity ? hdr_format : SDL_GPU_TEXTUREFORMAT_INVALID,
                .extra_write = request.velocity});
        }
        if (request.velocity) {
            // The velocity too (TAA with no pre-pass): only the discard-free opaque stock variants have velocity
            // versions; the others' copies are drawn one draw each (as for a failed pipeline).
            if (!_taa_retained_available || m.surface || !m.opaque_depth)
                return nullptr;
            return _owner->_pipelines.get(
                GpuPipelineKey{.vertex = _draw_material_velocity_vertex.handle(),
                               .fragment = _opaque_material_velocity_fragments[variant].handle(),
                               .blend = GpuBlendMode::Replace,
                               .format = request.format,
                               .layout = GpuVertexLayout::MeshVertices,
                               .depth_stencil = _depth_format,
                               .depth = GpuDepthTest::TestWrite,
                               .cull = m.cull ? GpuCull::Back : GpuCull::None,
                               .samples = sample_count(request.samples),
                               .extra_format = hdr_format,
                               .extra_write = true});
        }
        const auto ordinary =
            (m.surface ? m.surface->variants[surface_required_variants3d + variant] : _draw_material_fragments[variant])
                .handle();
        const bool opaque = m.opaque_depth && !m.surface && _opaque_material_fragments[variant];
        GpuPipelineKey key{.vertex = _draw_material_vertex.handle(),
                           .fragment = opaque ? _opaque_material_fragments[variant].handle() : ordinary,
                           .blend = GpuBlendMode::Replace,
                           .format = request.format,
                           .layout = GpuVertexLayout::MeshVertices,
                           .depth_stencil = _depth_format,
                           .depth = GpuDepthTest::TestWrite,
                           .cull = m.cull ? GpuCull::Back : GpuCull::None,
                           .samples = sample_count(request.samples)};
        auto* result = _owner->_pipelines.get(key);
        if (!result && opaque) {
            key.fragment = ordinary;
            result = _owner->_pipelines.get(key);
        }
        return result;
    }
    return pipeline(request.format, request.samples, m.cull, m.pass, m.mask,
                    m.custom ? m.custom->shader.handle() : nullptr, request.velocity, request.skinned, request.fog,
                    request.lights, m.unlit, request.indexed, m.custom ? nullptr : m.surface, false, request.baked);
}

GpuRenderer3D::MaterialUniforms GpuRenderer3D::material_uniforms(const Material3D& material, Unlit unlit) {
    return {{unlit != Unlit::Off && material.emission_mode == EmissionMode3D::Independent ? 0.0f : material.emissive,
             material.unlit || material.wireframe ? 1.0f : 0.0f, material.receives_shadow ? 1.0f : 0.0f,
             // (a cut-out's cutoff; negative: opaque, its alpha means nothing; 0: blended by it)
             material.blend == Blend3D::Mask                            ? std::max(material.alpha_cutoff, 1e-6f)
             : material.blend == Blend3D::Opaque && !material.wireframe ? -1.0f
                                                                        : 0.0f},
            {material.metallic, material.roughness, material.normal_scale, material.occlusion_strength},
            {material.normal ? 1.0f : 0.0f, material.emissive_texture ? 1.0f : 0.0f,
             pass_of(material) == Pass::Opaque ? 1.0f : 0.0f, pass_of(material) == Pass::Additive ? 1.0f : 0.0f},
            {material.emission_color.r, material.emission_color.g, material.emission_color.b,
             material.emission_mode == EmissionMode3D::Independent ? 1.0f : 0.0f},
            {material.uv_scale.x, material.uv_scale.y, material.uv_offset.x, material.uv_offset.y}};
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::sky_pipeline(SDL_GPUTextureFormat format, u32 samples, bool velocity) const {
    if (!_sky_available || (velocity && !_sky_velocity_shader)) {
        return nullptr;
    }
    // Reverse Z: the sky is drawn at depth 0 and passes where the depth buffer still holds the far plane (cleared to 0)
    // and nowhere something was drawn (greater than 0). Replaces: it is opaque.
    return _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                 .fragment = (velocity ? _sky_velocity_shader : _sky_shader).handle(),
                                                 .blend = GpuBlendMode::Replace,
                                                 .format = format,
                                                 .layout = GpuVertexLayout::None,
                                                 .depth_stencil = _depth_format,
                                                 .depth = GpuDepthTest::Test,
                                                 .samples = sample_count(samples),
                                                 .extra_format = velocity ? hdr_format : SDL_GPU_TEXTUREFORMAT_INVALID,
                                                 .extra_write = velocity});
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::particle_pipeline(SDL_GPUTextureFormat format, u32 samples,
                                                          ParticleBlend3D blend, bool soft, bool velocity,
                                                          bool reactive, bool local, bool shadows, bool gpu) const {
    if (!_particles_available || (soft && !_soft_particles_available)) {
        return nullptr;
    }
    // Tested against the depth, never written; premultiplied targets (additive adds, and keeps the destination's
    // alpha).
    return _owner->_pipelines.get(GpuPipelineKey{
        .vertex = (reactive && gpu  ? _particle_gpu_temporal_vertex
                   : reactive       ? _particle_temporal_vertex
                   : gpu && shadows ? _particle_gpu_shadow
                   : gpu && local   ? _particle_gpu_light
                   : gpu            ? _particle_gpu_vertex
                   : shadows        ? _particle_shadow_vertex
                   : local          ? _particle_light_vertex
                                    : _particle_vertex_shader)
                      .handle(),
        .fragment =
            (shadows ? (reactive ? (soft ? _particle_soft_reactive_shadow_shader : _particle_reactive_shadow_shader)
                                 : (soft ? _particle_soft_shadow_shader : _particle_shadow_shader))
             : local ? (reactive ? (soft ? _particle_soft_reactive_light_shader : _particle_reactive_light_shader)
                                 : (soft ? _particle_soft_light_shader : _particle_light_shader))
                     : (reactive ? (soft ? _particle_soft_reactive_shader : _particle_reactive_shader)
                                 : (soft ? _particle_soft_shader : _particle_shader)))
                .handle(),
        .blend = reactive                             ? GpuBlendMode::Replace
                 : blend == ParticleBlend3D::Additive ? GpuBlendMode::PremultipliedAdditive
                                                      : GpuBlendMode::Premultiplied,
        .format = format,
        .layout = GpuVertexLayout::None,
        .depth_stencil = _depth_format,
        .depth = GpuDepthTest::Test,
        .cull = GpuCull::None,
        .samples = sample_count(samples),
        .extra_format = velocity ? hdr_format : SDL_GPU_TEXTUREFORMAT_INVALID,
        .extra_write = false,
        .write_mask = SDL_GPUColorComponentFlags(reactive ? SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_B |
                                                                SDL_GPU_COLORCOMPONENT_A
                                                          : SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G |
                                                                SDL_GPU_COLORCOMPONENT_B | SDL_GPU_COLORCOMPONENT_A)});
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::sky_velocity_pipeline(SDL_GPUTextureFormat depth) const {
    if (!_sky_velocity_only_shader) {
        return nullptr;
    }
    return _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                 .fragment = _sky_velocity_only_shader.handle(),
                                                 .blend = GpuBlendMode::Replace,
                                                 .format = hdr_format,
                                                 .layout = GpuVertexLayout::None,
                                                 .depth_stencil = depth,
                                                 .depth = GpuDepthTest::Test});
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::velocity_pipeline(SDL_GPUTextureFormat depth, bool cull, bool mask,
                                                          bool skinned, const GpuSurfaceShader3D* surface, bool morph,
                                                          bool indexed) const {
    if (skinned && !_skinning_available) {
        return nullptr;
    }
    // The pre-pass with velocity: one sample, the normal and the velocity in four floats.
    const bool moves = surface && surface->offsets() && !skinned;
    if (indexed && (skinned || morph || moves || !_prepass_velocity_indexed_vertex))
        return nullptr; // (a retained table's copies are none of those: taa_retainable)
    const GpuShader& plain =
        indexed   ? _prepass_velocity_indexed_vertex
        : skinned ? (morph ? _prepass_velocity_morph_skinned_vertex_shader : _prepass_velocity_skinned_vertex_shader)
                  : (morph ? _prepass_velocity_morph_vertex_shader : _prepass_velocity_vertex_shader);
    return _owner->_pipelines.get(
        GpuPipelineKey{.vertex = moves ? surface->vertex(SurfaceVariant3D::VertexPrepassVelocity) : plain.handle(),
                       .fragment = mask && surface && surface->masks()
                                       ? surface->mask(SurfaceVariant3D::PrepassVelocityMask)
                                       : (mask ? _prepass_velocity_mask_shader : _prepass_velocity_shader).handle(),
                       .blend = GpuBlendMode::Replace,
                       .format = hdr_format,
                       .layout = skinned ? GpuVertexLayout::SkinnedMeshVertices : GpuVertexLayout::MeshVertices,
                       .depth_stencil = depth,
                       .depth = GpuDepthTest::TestWrite,
                       .cull = cull ? GpuCull::Back : GpuCull::None});
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::fullscreen(SDL_GPUShader* fragment, SDL_GPUTextureFormat format) const {
    return _post.fullscreen(fragment, format);
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::fullscreen_additive(SDL_GPUShader* fragment,
                                                            SDL_GPUTextureFormat format) const {
    return _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                 .fragment = fragment,
                                                 .blend = GpuBlendMode::PremultipliedAdditive,
                                                 .format = format,
                                                 .layout = GpuVertexLayout::None});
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

namespace {

// The float an IEEE half holds.
f32 from_half(u16 h) {
    const u32 sign = static_cast<u32>(h >> 15) << 31;
    const u32 exponent = (h >> 10) & 31u, mantissa = h & 1023u;
    u32 bits;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else { // subnormal: normalised
            u32 e = 113, m = mantissa;
            while (!(m & 1024u)) {
                m <<= 1;
                --e;
            }
            bits = sign | (e << 23) | ((m & 1023u) << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7F800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 112) << 23) | (mantissa << 13);
    }
    f32 x;
    std::memcpy(&x, &bits, sizeof(x));
    return x;
}

// An IEEE half of `x` (round to nearest, clamped to what a half holds).
u16 to_half(f32 x) {
    u32 bits;
    std::memcpy(&bits, &x, sizeof(bits));
    const u32 sign = (bits >> 16) & 0x8000u;
    if (!(x == x)) {
        return static_cast<u16>(sign | 0x7e00u);
    }
    x = std::clamp(std::abs(x), 0.0f, 65504.0f);
    std::memcpy(&bits, &x, sizeof(bits));
    const i32 exponent = static_cast<i32>((bits >> 23) & 0xffu) - 127 + 15;
    if (exponent <= 0) {
        if (exponent < -10) {
            return static_cast<u16>(sign);
        }
        const u32 mantissa = (bits & 0x7fffffu) | 0x800000u;
        const u32 shift = static_cast<u32>(14 - exponent);
        return static_cast<u16>(sign | ((mantissa + (1u << (shift - 1))) >> shift));
    }
    const u32 rounded = (bits & 0x7fffffu) + 0x1000u;
    return static_cast<u16>(sign | (static_cast<u32>(exponent) << 10) + (rounded >> 13));
}

constexpr u32 environment_samples = 256;
constexpr u32 irradiance_samples = 512;

} // namespace

std::shared_ptr<IMaterialShaderBackend3D> GpuRenderer3D::create_material_shader(std::span<const u8> spirv) {
    try {
        auto shader = std::make_shared<GpuMaterialShader3D>();
        std::string error;
        const auto layout = reflect_spirv({spirv.data(), static_cast<u32>(spirv.size())}, &error);
        if (!layout || layout->execution_model != 4)
            throw std::runtime_error("material shader must be a reflected fragment module: " + error);
        u32 samplers = 12;
        for (const auto& r : layout->resources)
            if (r.kind == ShaderResourceKind::SampledTexture && r.set == 2) {
                if (r.binding >= 16)
                    throw std::runtime_error("material sampled binding exceeds fifteen");
                samplers = std::max(samplers, r.binding + 1);
                // Baked lighting's probes (KIN_BAKED_LIGHT): the only 3D sampler a material may have, at 13; the
                // bake's pages at 12 then, and its own inputs after them.
                if (r.binding == 13 && r.dimensions == 3)
                    shader->baked = true;
            }
        if (samplers > 16)
            throw std::runtime_error("material sampler limit is sixteen (twelve reserved)");
        if (shader->baked) {
            shader->first_input = 14;
            samplers = std::max(samplers, 14u);
        }
        shader->textures.resize(samplers - shader->first_input);
        std::array<bool, 4> texture_slots{};
        std::array<bool, 16> sampled_bindings{};
        std::array<bool, 8> buffer_slots{};
        u32 buffer_count = 0;
        for (const auto& r : layout->resources) {
            if (r.elements != 1)
                throw std::runtime_error("material descriptor arrays unsupported; use individual bindings");
            if (r.kind == ShaderResourceKind::SampledTexture && r.set == 2) {
                if (sampled_bindings[r.binding])
                    throw std::runtime_error("duplicate sampled material binding");
                sampled_bindings[r.binding] = true;
                if (shader->baked && (r.binding == 12 || r.binding == 13)) {
                    if (r.binding == 12 && (r.dimensions != 2 || !r.arrayed || r.comparison))
                        throw std::runtime_error("baked lighting's pages (binding 12) must be a 2D array");
                    continue;
                }
                if (r.dimensions != 2 || r.multisampled || r.sample_type == ShaderSampleType::Unknown ||
                    r.sample_type == ShaderSampleType::Sint)
                    throw std::runtime_error("material sampled inputs require float/unsigned 2D or 2D-array images");
                if (r.binding < 12) {
                    const bool shadow = r.binding == 1 || r.binding == 10 || r.binding == 11;
                    if (r.arrayed != shadow || r.comparison != shadow || r.sample_type != ShaderSampleType::Float)
                        throw std::runtime_error("reserved material sampler layout mismatch");
                } else {
                    texture_slots[r.binding - shader->first_input] = true;
                    shader->textures[r.binding - shader->first_input] = r;
                }
            } else if (r.kind == ShaderResourceKind::StorageBuffer && r.set == 2) {
                if (r.binding < samplers || r.binding >= samplers + 8 || !r.read_only || !r.min_bytes)
                    throw std::runtime_error("material buffers must be read-only, bounded, and follow all samplers");
                if (buffer_slots[r.binding - samplers])
                    throw std::runtime_error("duplicate material storage binding");
                buffer_slots[r.binding - samplers] = true;
                buffer_count = std::max(buffer_count, r.binding - samplers + 1);
            } else if (r.kind == ShaderResourceKind::UniformBuffer && r.set == 3 && r.binding < 4 &&
                       r.min_bytes <= 4096) {
                // Existing frame/material/custom+fog/local blocks, including legacy prefixes.
            } else
                throw std::runtime_error("unsupported material descriptor set, kind or uniform slot");
        }
        for (u32 i = 0; i < samplers - shader->first_input; ++i)
            if (!texture_slots[i])
                throw std::runtime_error(
                    "extra sampled texture bindings must be dense from twelve (fourteen with baked "
                    "lighting)");
        shader->buffers.resize(buffer_count);
        for (u32 i = 0; i < buffer_count; ++i)
            if (!buffer_slots[i])
                throw std::runtime_error("material storage bindings must be dense after samplers");
        for (const auto& r : layout->resources)
            if (r.kind == ShaderResourceKind::StorageBuffer)
                shader->buffers[r.binding - samplers] = r;
        shader->device = _device->shared();
        shader->shader = GpuShader::from_bytes(*_device, SDL_GPU_SHADERSTAGE_FRAGMENT, SDL_GPU_SHADERFORMAT_SPIRV,
                                               spirv, 4, samplers, buffer_count);
        _material_shaders.push_back(shader); // kept: pipelines name it for good
        return shader;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: material shader not made", (LogFields{{.name = "reason", .value = e.what()}}));
        return {};
    }
}

std::shared_ptr<ISurfaceShaderBackend3D>
GpuRenderer3D::create_surface_shader(std::span<const std::span<const u8>, surface_variant_count3d> spirv) {
    try {
        auto shader = std::make_shared<GpuSurfaceShader3D>();
        bool layout_known = false; // whether a variant so far has shown which layout the shader has
        bool subsurface = true;    // whether every lit variant's material block has subsurface scattering's fields
        // First which layout (the graph maps' or not), from any variant that shows it; then each variant made.
        for (u32 pass = 0; pass < 2; ++pass)
            for (u32 i = 0; i < surface_variant_count3d; ++i) {
                if (i >= surface_required_variants3d && spirv[i].empty())
                    continue; // a merged draws' variant it lacks
                std::string error;
                const auto layout = reflect_spirv({spirv[i].data(), static_cast<u32>(spirv[i].size())}, &error);
                if (surface_vertex_variant(i)) { // a vertex variant (an offset): its maps, storage and blocks
                    if (pass == 0)
                        continue;
                    if (!layout || layout->execution_model != 0)
                        throw std::runtime_error("surface vertex variants must be reflected vertex modules: " + error);
                    u32 samplers = 0, storage = 0, uniforms = 0;
                    for (const auto& r : layout->resources) {
                        if (r.kind == ShaderResourceKind::SampledTexture && r.set == 0 && r.binding < 6)
                            samplers = std::max(samplers, r.binding + 1);
                        else if (r.kind == ShaderResourceKind::StorageBuffer && r.set == 0 && r.binding >= 6)
                            storage = std::max(storage, r.binding - 6 + 1);
                        else if (r.kind == ShaderResourceKind::UniformBuffer && r.set == 1 && r.binding < 2)
                            uniforms = std::max(uniforms, r.binding + 1);
                        else
                            throw std::runtime_error("surface vertex variant " + std::to_string(i) +
                                                     " binds beyond kin's vertex layout");
                    }
                    // (All six map slots and both blocks: what a draw binds, whether the offset reads them or not.)
                    shader->variants[i] =
                        GpuShader::from_bytes(*_device, SDL_GPU_SHADERSTAGE_VERTEX, SDL_GPU_SHADERFORMAT_SPIRV,
                                              spirv[i], 2, 6, std::max(storage, u32(1)));
                    (void)samplers;
                    (void)uniforms;
                    continue;
                }
                if (!layout || layout->execution_model != 4)
                    throw std::runtime_error("surface shader variants must be reflected fragment modules: " + error);
                // The stock variant's layout (mesh.frag ... mesh_velocity_light_fog.frag, as made above): the light
                // variants' 15 samplers and 4 storage buffers (shadows, GI, the light grid, the area lights), one
                // uniform block more with fog; the velocity variants the same as the others; the merged draws' (as
                // mesh_material.frag's) their draws' records after them, and the surface's parameters after those.
                // (Baked lighting's are light variants: the bake's pages and probes in the GI's places.)
                const bool baked = i >= surface_baked_variant3d;
                const bool lights = baked || (i & 2) != 0,
                           fog = baked ? ((i - surface_baked_variant3d) & 1) != 0 : (i & 1) != 0,
                           merged = i >= surface_required_variants3d && i < surface_mask_variant3d,
                           mask = i >= surface_mask_variant3d && !baked;
                // A cut-out's: the five maps and the cut-out block (the visibility pass's query block too).
                const u32 uniforms =
                    mask ? 1 + u32(i == u32(SurfaceVariant3D::VisibilityMask)) : (lights ? 3 : 2) + u32(fog);
                u32 samplers = mask ? 5 : lights ? 15 : 10;
                // (the light variants' last: the screen-space reflections, which older SPIR-V does not read)
                const u32 storage = mask ? 0 : (lights ? 5 : 0) + (merged ? 2 : 0);
                // Material3D::graph_maps, the sampler after the stock ones in every variant but the cut-outs (shaders
                // made with kin_material.inc.glsl since graph maps; older SPIR-V has the stock layout): seen by that
                // sampler, or by storage buffers that start one binding later (a variant that reads no graph map has
                // none of it).
                // The fog variants' last sampler since volumetric fog (uFogVolume, the only 3D one; older SPIR-V has
                // none, and its blended surfaces add none of the volume's light).
                bool volume = false;
                if (!mask) {
                    std::optional<bool> shifted;
                    u32 first_storage = ~0u;
                    for (const auto& r : layout->resources) {
                        // (the fog volume past the stock samplers: a baked variant's probes are 3D too, at 13)
                        if (r.kind == ShaderResourceKind::SampledTexture && r.set == 2 && r.dimensions == 3 &&
                            r.binding >= samplers)
                            volume = true;
                        else if (r.kind == ShaderResourceKind::SampledTexture && r.set == 2 && r.binding == samplers)
                            shifted = true;
                        if (r.kind == ShaderResourceKind::StorageBuffer && r.set == 2)
                            first_storage = std::min(first_storage, r.binding);
                    }
                    if (!shifted && first_storage != ~0u)
                        shifted = first_storage == samplers + 1 + u32(volume);
                    if (shifted) {
                        if (layout_known && *shifted != shader->graph_maps)
                            throw std::runtime_error("surface shader variant " + std::to_string(i) +
                                                     " differs from the others on the graph maps' sampler");
                        shader->graph_maps = *shifted;
                        layout_known = true;
                    }
                }
                if (pass == 0)
                    continue;
                if (!mask)
                    samplers += u32(shader->graph_maps);
                if (fog && !mask) {
                    (lights ? shader->fog_volume_lit : shader->fog_volume) = volume;
                    samplers += u32(volume);
                }
                for (const auto& r : layout->resources)
                    if ((r.kind == ShaderResourceKind::SampledTexture && (r.set != 2 || r.binding >= samplers)) ||
                        (r.kind == ShaderResourceKind::StorageBuffer &&
                         (r.set != 2 || r.binding < samplers || r.binding >= samplers + storage)) ||
                        (r.kind == ShaderResourceKind::UniformBuffer && (r.set != 3 || r.binding >= uniforms)))
                        throw std::runtime_error("surface shader variant " + std::to_string(i) +
                                                 " binds beyond kin's mesh shader layout");
                if (!mask && !merged) {
                    u32 block = 0;
                    for (const auto& r : layout->resources)
                        if (r.kind == ShaderResourceKind::UniformBuffer && r.set == 3 && r.binding == 1)
                            block = r.min_bytes;
                    subsurface = subsurface && block >= sizeof(SurfaceMaterialUniforms);
                }
                shader->variants[i] =
                    GpuShader::from_bytes(*_device, SDL_GPU_SHADERSTAGE_FRAGMENT, SDL_GPU_SHADERFORMAT_SPIRV, spirv[i],
                                          uniforms, samplers, storage);
            }
        shader->device = _device->shared();
        shader->subsurface = subsurface;
        if (shader->graph_maps && !_white_maps) {
            static constexpr u8 white[4] = {255, 255, 255, 255};
            const u8* const layer = white;
            _white_maps = create_map_array({1, 1}, {&layer, 1});
            if (!_white_maps)
                throw std::runtime_error("the graph maps' white layer cannot be made");
        }
        _surface_shaders.push_back(shader); // kept: pipelines name its variants for good
        return shader;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: surface shader not made", (LogFields{{.name = "reason", .value = e.what()}}));
        return {};
    }
}

Texture GpuRenderer3D::create_map_array(Vec2i size, std::span<const u8* const> layers) {
    try {
        auto texture = _device->create_texture_array(u32(size.x), u32(size.y), layers);
        return Texture{std::make_shared<GpuTextureBackend>(std::move(texture), false, ScaleMode::Mipmapped,
                                                           TextureFormat::Rgba8, true, u32(layers.size()))};
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: map array not made", (LogFields{{.name = "reason", .value = e.what()}}));
        return {};
    }
}

Result3D<MaterialInputs3D> GpuRenderer3D::create_material_inputs(const MaterialShader3D& source,
                                                                 std::span<const Texture> textures,
                                                                 std::span<const DataBuffer> buffers) {
    const auto fail = [](const char* reason) { return Result3D<MaterialInputs3D>{std::nullopt, {reason}}; };
    const auto shader = std::dynamic_pointer_cast<GpuMaterialShader3D>(source.backend());
    if (!shader || !shader->valid() || !shader->shader.belongs_to(_device->handle()))
        return fail("shader belongs to another backend/device or expired");
    if (textures.size() != shader->textures.size() || buffers.size() != shader->buffers.size())
        return fail("material input counts differ from shader layout");
    for (std::size_t i = 0; i < textures.size(); ++i) {
        const auto& texture = textures[i];
        const auto* gpu = dynamic_cast<const GpuTextureBackend*>(texture.backend().get());
        const auto& type = shader->textures[i];
        if (!gpu || !gpu->texture() || !gpu->texture().belongs_to(_device->handle()) ||
            !(gpu->texture().usage() & SDL_GPU_TEXTUREUSAGE_SAMPLER))
            return fail("sampled input is not a texture of this device");
        const bool integer = texture.format() == TextureFormat::R16Uint || texture.format() == TextureFormat::Rg16Uint;
        const bool depth =
            texture.format() == TextureFormat::Depth32Float || texture.format() == TextureFormat::Depth24Unorm;
        if (type.arrayed != bool(texture.array_layers()) || integer != (type.sample_type == ShaderSampleType::Uint) ||
            (type.comparison && (!depth || !_compare_sampler)))
            return fail("material sampled input array/numeric/comparison type mismatch");
    }
    for (std::size_t i = 0; i < buffers.size(); ++i) {
        const auto* gpu = dynamic_cast<const GpuDataBuffer*>(buffers[i].backend().get());
        if (!gpu || !gpu->buffer() || !gpu->buffer().belongs_to(_device->handle()) ||
            buffers[i].size() < shader->buffers[i].min_bytes)
            return fail("material buffer is foreign, invalid or smaller than its reflected block");
    }
    auto inputs = std::make_shared<GpuMaterialInputs3D>();
    inputs->device = _device->shared();
    inputs->shader = shader;
    inputs->input_textures.assign(textures.begin(), textures.end());
    inputs->input_buffers.assign(buffers.begin(), buffers.end());
    return {MaterialInputs3D{std::move(inputs)}, {}};
}

bool GpuRenderer3D::validate_material_inputs(const Scene3D& scene, std::span<const Texture> outputs, u64* signature,
                                             std::vector<const Scene3D::Draw*>* refused) const {
    _refusal = nullptr;
    const auto refuse = [&](const Scene3D::Draw& draw, const char* why) {
        _refusal = why;
        if (refused)
            refused->push_back(&draw);
        return refused != nullptr; // (left out; without a list, the scene is refused)
    };
    for (const auto& system : scene.gpu_particle_draws()) {
        const auto* p = dynamic_cast<const GpuParticles3D*>(system.backend().get());
        if (!p || !p->initialized || !p->sprites->belongs_to(_device->handle())) {
            _refusal = "a GPU particle system is not this renderer's";
            return false;
        }
        for (const auto& output : outputs)
            if (p->desc.look.texture && p->desc.look.texture == output) {
                _refusal = "a GPU particle system's texture is the picture being drawn";
                return false;
            }
    }
    const u64 epoch = ++_input_validation_epoch;
    u64 key = 0;
    const Scene3D* overlay = scene.overlay_if_any();
    const std::array<u64, 4> scan_key{scene.draw_identity(), scene.draw_revision(),
                                      overlay ? overlay->draw_identity() : 0, overlay ? overlay->draw_revision() : 0};
    auto scan = std::ranges::find_if(_input_scans, [&](const InputScan& s) { return s.key == scan_key; });
    if (scan == _input_scans.end()) {
        scan = _input_scans.begin() + (_input_scan_next++ % _input_scans.size());
        scan->key = scan_key;
        scan->draws.clear();
        u32 at = 0;
        for (const auto* source : {&scene, overlay})
            if (source)
                for (const auto& draw : source->draws()) {
                    if (draw.material.shader.backend() || draw.material.surface.backend() ||
                        draw.material.inputs.backend())
                        scan->draws.push_back(at);
                    ++at;
                }
    }
    const std::size_t own = scene.draws().size();
    for (const u32 at : scan->draws) {
        const Scene3D::Draw& draw = at < own ? scene.draws()[at] : overlay->draws()[at - own];
        const auto* shader = dynamic_cast<const GpuMaterialShader3D*>(draw.material.shader.backend().get());
        const auto* inputs = dynamic_cast<const GpuMaterialInputs3D*>(draw.material.inputs.backend().get());
        if (draw.material.shader.backend() &&
            (!shader || !shader->valid() || !shader->shader.belongs_to(_device->handle()))) {
            if (!refuse(draw, "a material's custom shader is not a valid one of this device's"))
                return false;
            continue;
        }
        if (const auto& surface = draw.material.surface.backend()) {
            const auto* gpu = dynamic_cast<const GpuSurfaceShader3D*>(surface.get());
            if (!gpu || !gpu->valid() || !gpu->variants[0].belongs_to(_device->handle())) {
                if (!refuse(draw, "a material's surface shader is not a valid one of this device's"))
                    return false;
                continue;
            }
        }
        if (draw.material.inputs.backend() &&
            (!inputs || !inputs->valid() || inputs->shader.get() != shader || *inputs->device != _device->handle())) {
            if (!refuse(draw, "a material's inputs were made for another shader or device"))
                return false;
            continue;
        }
        if (shader && (!shader->textures.empty() || !shader->buffers.empty()) && !inputs) {
            if (!refuse(draw, "a material's custom shader reads inputs and the material has none "
                              "(Material3D::inputs)"))
                return false;
            continue;
        }
        if (!inputs || inputs->validation_epoch == epoch)
            continue;
        inputs->validation_epoch = epoch;
        // Pending 2D target writes must publish their content revisions
        // before the stock temporal signature observes these inputs.
        if (signature && _owner->_frame && _owner->_batch.has_writes())
            _owner->flush_to_frame();
        u64 value = 1469598103934665603ull;
        taa_hash(value, shader);
        bool feedback = false;
        for (const auto& texture : inputs->input_textures)
            for (const auto& output : outputs)
                feedback = feedback || texture == output;
        if (feedback) {
            if (!refuse(draw, "a material's input is the picture being drawn"))
                return false;
            inputs->validation_epoch = 0; // (looked at again for another draw that reads it)
            continue;
        }
        for (const auto& texture : inputs->input_textures) {
            const auto* backend = static_cast<const GpuTextureBackend*>(texture.backend().get());
            taa_hash(value, backend);
            taa_hash(value, backend->version());
            taa_hash(value, backend->scale_mode());
        }
        for (const auto& buffer : inputs->input_buffers) {
            const auto* backend = buffer.backend().get();
            taa_hash(value, backend);
            taa_hash(value, backend->version());
        }
        inputs->signature = value;
        if (key == 0)
            key = 1469598103934665603ull;
        taa_hash(key, value);
    }
    if (signature)
        *signature = key;
    return true;
}

std::shared_ptr<GpuEnvironment3D> GpuRenderer3D::allocate_environment(u32 w, u32 h) {
    constexpr SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    auto environment = std::make_shared<GpuEnvironment3D>();
    const auto make = [&](u32 w, u32 h, u32 levels, SDL_GPUTextureUsageFlags usage) {
        SDL_GPUTextureCreateInfo info{};
        info.type = SDL_GPU_TEXTURETYPE_2D;
        info.format = format;
        info.usage = usage;
        info.width = w;
        info.height = h;
        info.layer_count_or_depth = 1;
        info.num_levels = levels;
        info.sample_count = SDL_GPU_SAMPLECOUNT_1;
        SDL_GPUTexture* texture = tracked_create_texture(_device->handle(), &info);
        if (!texture) {
            throw std::runtime_error(std::string{"SDL_CreateGPUTexture failed: "} + SDL_GetError());
        }
        _device->poison_texture(texture, format, w, h, 1, levels,
                                usage); // KIN_POISON_TEXTURES: a debug aid, nothing when unset
        return GpuTexture{_device->shared(), texture, w, h, format};
    };
    // The levels the GPU can fill: by the shorter side, not the longer. A 2:1 picture's 1 x 1 level was
    // never written (SDL's blit chain stops at an empty extent), and the filter's widest lobes read it:
    // whatever its memory held went into the specular levels (stale values, now and then a NaN: a green sky).
    const u32 source_levels = GpuDevice::complete_mip_levels(w, h);
    constexpr SDL_GPUTextureUsageFlags source_usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    environment->source = make(w, h, source_levels, source_usage);
    // The mirror level as wide as the picture, up to 1024; a level more
    // rough each, to the roughest at a sixteenth of that.
    const u32 sw = std::clamp(w, 64u, 1024u);
    u32 levels = 1;
    while (levels < 7 && (sw >> levels) >= 16) {
        ++levels;
    }
    environment->levels = levels;
    environment->specular =
        make(sw, sw / 2, levels, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
    environment->irradiance =
        make(64, 32, 1, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
    return environment;
}

std::shared_ptr<IBakedLightingBackend3D> GpuRenderer3D::create_baked_lighting(const BakedLightingData3D& baked) {
    if (!_baked_available) {
        return {};
    }
    try {
        auto out = std::make_shared<GpuBakedLighting3D>();
        // The pages: each in the corner of a layer as large as the largest; the placements' scale and offset onto it.
        u32 w = 1, h = 1;
        for (const LightmapPage3D& page : baked.pages) {
            w = std::max(w, static_cast<u32>(page.size.x));
            h = std::max(h, static_cast<u32>(page.size.y));
        }
        const u32 layers = std::max<u32>(1, static_cast<u32>(baked.pages.size()));
        std::vector<u16> halves(static_cast<std::size_t>(w) * h * 4 * layers, 0);
        for (u32 p = 0; p < baked.pages.size(); ++p) {
            const LightmapPage3D& page = baked.pages[p];
            if (page.rgb.size() != 3 * static_cast<std::size_t>(page.size.x) * page.size.y)
                return {};
            for (u32 y = 0; y < static_cast<u32>(page.size.y); ++y) {
                for (u32 x = 0; x < static_cast<u32>(page.size.x); ++x) {
                    const f32* c = page.rgb.data() + 3 * (static_cast<std::size_t>(y) * page.size.x + x);
                    u16* t = halves.data() + 4 * ((static_cast<std::size_t>(p) * h + y) * w + x);
                    t[0] = to_half(c[0]);
                    t[1] = to_half(c[1]);
                    t[2] = to_half(c[2]);
                    t[3] = to_half(1.0f);
                }
            }
        }
        out->pages = _device->create_half_texture(w, h, layers, false, halves);
        std::vector<f32> placements(std::max<std::size_t>(1, baked.placements.size()) * 8, 0.0f);
        for (std::size_t i = 0; i < placements.size() / 8; ++i) {
            f32* r = placements.data() + 8 * i;
            r[4] = -1.0f;
            if (i >= baked.placements.size() || !baked.placements[i].placed())
                continue;
            const LightmapPlacement3D& p = baked.placements[i];
            if (p.page >= baked.pages.size())
                return {};
            const f32 sx = static_cast<f32>(baked.pages[p.page].size.x) / static_cast<f32>(w);
            const f32 sy = static_cast<f32>(baked.pages[p.page].size.y) / static_cast<f32>(h);
            r[0] = p.scale_offset.x * sx;
            r[1] = p.scale_offset.y * sy;
            r[2] = p.scale_offset.z * sx;
            r[3] = p.scale_offset.w * sy;
            r[4] = static_cast<f32>(p.page);
        }
        out->placements = _device->create_buffer(SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ, placements.data(),
                                                 static_cast<u32>(placements.size() * sizeof(f32)));
        // The probes: six grids along z: red's, green's then blue's a, b.x, b.y, b.z, then their visibility's x, y and
        // z ways (the + way's mean and mean square, the - way's).
        const BakedProbes3D& probes = baked.probes;
        if (!probes.empty()) {
            const u32 nx = probes.count[0], ny = probes.count[1], nz = probes.count[2];
            const std::size_t n = static_cast<std::size_t>(nx) * ny * nz;
            if (probes.sh.size() != n * 12 || (!probes.visibility.empty() && probes.visibility.size() != n * 12))
                return {};
            std::vector<u16> volume(n * 6 * 4);
            for (u32 c = 0; c < 6; ++c) {
                for (std::size_t probe = 0; probe < n; ++probe) {
                    const std::size_t texel = c * n + probe;
                    for (u32 k = 0; k < 4; ++k) {
                        const f32 value = c < 3                       ? probes.sh[12 * probe + 4 * c + k]
                                          : probes.visibility.empty() ? (k & 1 ? 1e4f : 100.0f)
                                                                      : probes.visibility[12 * probe + 4 * (c - 3) + k];
                        volume[4 * texel + k] = to_half(value);
                    }
                }
            }
            out->probes = _device->create_half_texture(nx, ny, 6 * nz, true, volume);
            out->probe_area = probes.area;
            out->probe_depth = nz;
        } else {
            const std::array<u16, 24> black{};
            out->probes = _device->create_half_texture(1, 1, 6, true, black);
        }
        return out;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: baked lighting not made", (LogFields{{.name = "reason", .value = e.what()}}));
        return {};
    }
}

std::shared_ptr<IEnvironmentBackend3D> GpuRenderer3D::create_environment(Vec2i size, std::span<const f32> rgb) {
    constexpr SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    if (!_filter_pipeline || !_environment_sampler) {
        return {};
    }
    try {
        const u32 w = static_cast<u32>(size.x), h = static_cast<u32>(size.y);
        std::shared_ptr<GpuEnvironment3D> environment = allocate_environment(w, h);
        std::vector<u16> texels(static_cast<std::size_t>(w) * h * 4);
        for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) {
            for (int c = 0; c < 3; ++c) {
                texels[i * 4 + static_cast<std::size_t>(c)] = to_half(rgb[i * 3 + static_cast<std::size_t>(c)]);
            }
            texels[i * 4 + 3] = to_half(1.0f);
        }
        _device->update_texture(environment->source.handle(), 0, 0, w, h, reinterpret_cast<const u8*>(texels.data()), 8,
                                true);
        // KIN_POISON_TEXTURES: the levels to be generated, filled with the poison after level 0's (cycling) upload.
        _device->poison_texture(environment->source.handle(), format, w, h, 1, GpuDevice::complete_mip_levels(w, h),
                                SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET, SDL_GPU_SAMPLECOUNT_1,
                                /*first_level=*/1);
        _device->generate_mipmaps(environment->source.handle());
        return environment;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: environment not made", (LogFields{{.name = "reason", .value = e.what()}}));
        return {};
    }
}

void GpuRenderer3D::filter_environment(SDL_GPUCommandBuffer* commands, GpuEnvironment3D& environment) {
    // One compute pass a level: the picture's own, then each rougher, then the diffuse.
    const auto filter = [&](const GpuTexture& target, u32 level, u32 mode, f32 roughness, u32 samples) {
        const SDL_GPUStorageTextureReadWriteBinding output{.texture = target.handle(), .mip_level = level};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &output, 1, nullptr, 0);
        if (!pass) {
            return;
        }
        SDL_BindGPUComputePipeline(pass, _filter_pipeline);
        const SDL_GPUTextureSamplerBinding source{environment.source.handle(), _environment_sampler};
        SDL_BindGPUComputeSamplers(pass, 0, &source, 1);
        const u32 w = std::max(1u, target.width() >> level), h = std::max(1u, target.height() >> level);
        const f32 params[8] = {static_cast<f32>(w),
                               static_cast<f32>(h),
                               roughness,
                               static_cast<f32>(mode),
                               static_cast<f32>(environment.source.width()),
                               static_cast<f32>(environment.source.height()),
                               static_cast<f32>(samples),
                               0.0f};
        SDL_PushGPUComputeUniformData(commands, 0, params, sizeof(params));
        SDL_DispatchGPUCompute(pass, (w + 7) / 8, (h + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
    };
    for (u32 level = 0; level < environment.levels; ++level) {
        const f32 roughness =
            environment.levels > 1 ? static_cast<f32>(level) / static_cast<f32>(environment.levels - 1) : 0.0f;
        filter(environment.specular, level, level == 0 ? 0u : 1u, roughness, environment_samples);
    }
    filter(environment.irradiance, 0, 2, 1.0f, irradiance_samples);
    environment.filtered = true;
    ++environment.generation;
}

namespace {
// A float texture of `layers` (an array when more than one) and `levels`, for the reflections.
GpuTexture reflection_texture(GpuDevice& device, u32 w, u32 h, u32 layers, u32 levels, SDL_GPUTextureUsageFlags usage) {
    constexpr SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT;
    SDL_GPUTextureCreateInfo info{};
    info.type = layers > 1 ? SDL_GPU_TEXTURETYPE_2D_ARRAY : SDL_GPU_TEXTURETYPE_2D;
    info.format = format;
    info.usage = usage;
    info.width = w;
    info.height = h;
    info.layer_count_or_depth = layers;
    info.num_levels = levels;
    info.sample_count = SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUTexture* texture = tracked_create_texture(device.handle(), &info);
    if (!texture)
        throw std::runtime_error(std::string{"SDL_CreateGPUTexture failed: "} + SDL_GetError());
    device.poison_texture(texture, format, w, h, layers, levels, usage);
    return GpuTexture{device.shared(), texture, w, h, format};
}
} // namespace

std::shared_ptr<IReflectionCaptureBackend3D> GpuRenderer3D::create_reflection_capture(u32 side) {
    if (!_panorama_pipeline || !_filter_pipeline || !_environment_sampler || !_lights_available)
        return {};
    try {
        auto capture = std::make_shared<GpuReflectionCapture3D>();
        capture->side = side;
        ViewOptions3D options;
        options.samples = 1;
        options.hdr = true;
        options.background = colors::black;
        capture->view = create_view({static_cast<i32>(side), static_cast<i32>(side)}, options);
        if (!capture->view)
            return {};
        capture->faces = reflection_texture(*_device, side, side, 6, 1, SDL_GPU_TEXTUREUSAGE_SAMPLER);
        const u32 w = 4 * side, h = 2 * side;
        capture->source = reflection_texture(*_device, w, h, 1, GpuDevice::complete_mip_levels(w, h),
                                             SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET |
                                                 SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        return capture;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: reflection capture not made", (LogFields{{.name = "reason", .value = e.what()}}));
        return {};
    }
}

bool GpuRenderer3D::global_illumination_lit(IViewBackend3D& base) const {
    const auto* view = dynamic_cast<const GpuView3D*>(&base);
    return view && view->_gi.lit && view->_gi.irradiance;
}

bool GpuRenderer3D::capture_reflection(IReflectionCaptureBackend3D& base, Scene3D& scene, Vec3f position,
                                       const ReflectionCaptureOptions3D& options, IViewBackend3D* lighting,
                                       RenderDebugStats3D& stats) {
    auto* capture = dynamic_cast<GpuReflectionCapture3D*>(&base);
    if (!capture)
        return false;
    // A capture loaded from a picture (create_reflection_capture_from) gets its view and faces the first time it is
    // captured: a face a quarter of its panorama's width.
    if (!capture->view) {
        try {
            const u32 side = std::max(16u, capture->source.width() / 4);
            ViewOptions3D view_options;
            view_options.samples = 1;
            view_options.hdr = true;
            view_options.background = colors::black;
            capture->view = create_view({static_cast<i32>(side), static_cast<i32>(side)}, view_options);
            capture->faces = reflection_texture(*_device, side, side, 6, 1, SDL_GPU_TEXTUREUSAGE_SAMPLER);
            capture->side = side;
        } catch (const std::exception& e) {
            KIN_LOG_WARN_F("render", "3D: reflection capture's views not made",
                           (LogFields{{.name = "reason", .value = e.what()}}));
            return false;
        }
    }
    auto* view = dynamic_cast<GpuView3D*>(capture->view.get());
    if (!view)
        return false;
    // Six square views, 90 degrees each, without the overlay or temporal anti-aliasing (each face would be one
    // jittered frame). Global illumination only borrowed from `lighting`'s view (its probes, as they stand): a view's
    // own is made over frames, and a capture's would start dark.
    const Camera3D camera = scene.camera;
    const bool overlay = scene.show_overlay;
    const bool taa = scene.taa.enabled;
    const CameraEffects3D effects = scene.camera_effects; // the eye's, not a probe's
    const bool gi = scene.global_illumination.enabled;
    const auto* lit_by = dynamic_cast<const GpuView3D*>(lighting);
    const bool borrow = gi && lit_by && lit_by != view && lit_by->_gi.lit && lit_by->_gi.irradiance;
    struct Restore { // the caller's scene, on every way out
        Scene3D& scene;
        const Camera3D& camera;
        const CameraEffects3D& effects;
        bool overlay, taa, gi;
        ~Restore() { now(); }
        void now() {
            scene.camera = camera;
            scene.show_overlay = overlay;
            scene.taa.enabled = taa;
            scene.camera_effects = effects;
            scene.global_illumination.enabled = gi;
        }
    };
    Restore restore{scene, camera, effects, overlay, taa, gi};
    std::optional<GiBorrow> lent{std::in_place, *this, borrow ? lit_by : nullptr, _gi_off};
    scene.show_overlay = false;
    scene.taa.enabled = false;
    scene.camera_effects = {};
    scene.global_illumination.enabled = borrow;
    struct Face {
        Vec3f forward, up;
    };
    static constexpr std::array<Face, 6> faces{{{{1, 0, 0}, {0, 1, 0}},
                                                {{-1, 0, 0}, {0, 1, 0}},
                                                {{0, 1, 0}, {0, 0, 1}},
                                                {{0, -1, 0}, {0, 0, -1}},
                                                {{0, 0, 1}, {0, 1, 0}},
                                                {{0, 0, -1}, {0, 1, 0}}}};
    struct Params {
        f32 size[4];
        f32 right[6][4], up[6][4], forward[6][4];
    } params{};
    const u32 side = capture->side;
    params.size[0] = static_cast<f32>(capture->source.width());
    params.size[1] = static_cast<f32>(capture->source.height());
    bool ok = true, flushed = false;
    struct Resume2D { // on every way out after a flush: the 2D draws made after the capture go on in this frame
        GpuRenderer3D& renderer;
        const bool& flushed;
        ~Resume2D() {
            if (flushed)
                renderer.resume_2d();
        }
    } resume{*this, flushed};
    for (u32 f = 0; f < 6 && ok; ++f) {
        Camera3D eye = Camera3D::look_at(position, position + faces[f].forward, 90.0f, faces[f].up);
        eye.z_near = options.z_near;
        eye.z_far = options.z_far > 0.0f ? options.z_far : camera.z_far;
        eye.hidden_id = options.hidden_id;
        put(params.right[f], eye.right(), 0.0f);
        put(params.up[f], eye.up(), 0.0f);
        put(params.forward[f], eye.forward(), 0.0f);
        if (!((options.faces >> f) & 1u))
            continue; // (kept as last captured)
        scene.camera = eye;
        ok = render(*view, scene, stats) && view->_scene;
        if (!ok)
            break;
        _owner->ensure_frame();
        _owner->flush_to_frame();
        flushed = true;
        SDL_GPUCommandBuffer* commands = _owner->_frame->command_buffer();
        if (SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands)) {
            const SDL_GPUTextureLocation from{.texture = view->_scene.handle()};
            const SDL_GPUTextureLocation to{.texture = capture->faces.handle(), .layer = f};
            SDL_CopyGPUTextureToTexture(copy, &from, &to, side, side, 1, false);
            SDL_EndGPUCopyPass(copy);
        } else {
            ok = false;
        }
    }
    lent.reset();
    restore.now();
    if (borrow)
        ++stats.reflection_gi_captures;
    if (!ok)
        return false;
    if (!options.publish) {
        ++stats.reflection_captures;
        return true; // (the faces kept for a later capture to publish)
    }
    // The faces into the panorama, then its mips (the filter reads them as an environment's). (With no face asked for
    // this time there may be no frame yet.)
    _owner->ensure_frame();
    _owner->flush_to_frame();
    flushed = true;
    SDL_GPUCommandBuffer* commands = _owner->_frame->command_buffer();
    const SDL_GPUStorageTextureReadWriteBinding output{.texture = capture->source.handle()};
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &output, 1, nullptr, 0);
    if (!pass)
        return false;
    SDL_BindGPUComputePipeline(pass, _panorama_pipeline);
    const SDL_GPUTextureSamplerBinding source{capture->faces.handle(), _owner->_sampler_linear};
    SDL_BindGPUComputeSamplers(pass, 0, &source, 1);
    SDL_PushGPUComputeUniformData(commands, 0, &params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (capture->source.width() + 7) / 8, (capture->source.height() + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    SDL_GenerateMipmapsForGPUTexture(commands, capture->source.handle());
    ++capture->captured;
    ++stats.reflection_captures;
    return true;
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

u32 GpuRenderer3D::ensure_shadow_map(u32 resolution, u32 layers, u32 portal_layers) {
    if (_shadow_format == SDL_GPU_TEXTUREFORMAT_INVALID || !_shadow_shader || !_shadow_vertex_shader) {
        return 0;
    }
    resolution = std::clamp(resolution, 64u, 8192u);
    layers = std::clamp(layers, 1u, max_shadow_cascades);
    const u32 cascades = layers;
    layers += std::min(portal_layers, max_portal_sun_maps);
    // A map with enough layers serves fewer cascades too (the others are not drawn).
    if (_shadow_map && _shadow_size == resolution && _shadow_layers >= std::min(layers, _shadow_layers_limit)) {
        return std::min(cascades, _shadow_layers);
    }
    // Asked for more layers than a device made before: not tried again.
    for (u32 attempt = std::min(layers, _shadow_layers_limit); attempt >= 1; --attempt) {
        try {
            _shadow_map =
                _device->create_target_array(resolution, resolution, attempt, _shadow_format,
                                             SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
            _shadow_size = resolution;
            _shadow_layers = attempt;
            ++_shadow_generation; // a new map: nothing cached is in it
            if (attempt < layers) {
                _shadow_layers_limit = attempt;
                KIN_LOG_WARN_F("render", "3D: fewer shadow cascades than asked",
                               (LogFields{{.name = "asked", .value = std::to_string(layers)},
                                          {.name = "made", .value = std::to_string(attempt)}}));
            }
            return std::min(cascades, attempt);
        } catch (const std::exception& e) {
            KIN_LOG_WARN_F("render", "3D: no shadow map",
                           (LogFields{{.name = "layers", .value = std::to_string(attempt)},
                                      {.name = "reason", .value = e.what()}}));
        }
    }
    _shadow_map = {};
    _shadow_size = 0;
    _shadow_layers = 0;
    ++_shadow_generation;
    return 0;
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
                                      RenderDebugStats3D& stats, bool blur_too) {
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
    const bool use_chain = static_cast<u64>(depth_w) * static_cast<u64>(depth_h) >= ao_chain_min_pixels;
    if (use_chain && build_ao_chain(commands, view, projection, u.shape[0])) {
        const PassMarker gtao_marker{commands, _gpu_markers, "kin3d.ao_horizons"};
        // The chain stands in for the depth as the first input.
        const std::array<SDL_GPUTextureSamplerBinding, 2> inputs{
            SDL_GPUTextureSamplerBinding{view._ao_chain.handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{view._ao_normals.handle(), _point_sampler}};
        if (compute_pass(commands, _gtao_chain_pipeline, view._ao_raw, inputs, &u, sizeof(u), part)) {
            ++stats.ao_dispatches;
            stats.ao_chain_built = 1;
            // The blurs (this one's, the contact shadows', the merged) read the chain's first level instead of the
            // depth.
            _chain_ready = _ao_blur_chain_pipeline && _ao_blur_both_chain_pipeline && _contact_blur_chain_pipeline;
            if (_chain_ready) {
                depth = inputs[0];
            }
        }
    } else {
        const PassMarker gtao_marker{commands, _gpu_markers, "kin3d.ao_horizons"};
        dispatch(_gtao_pipeline, view._ao_raw, view._ao_normals, &u, sizeof(u));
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

namespace {
// Whether `scene` asks for motion blur without temporal anti-aliasing (the view then runs TAA's passes for the velocity
// alone). Not in a view shading at a lower resolution (`render_scale` under 1), which needs real TAA.
bool blur_without_taa(const Scene3D& scene, f32 render_scale) {
    return scene.camera_effects.motion_blur.enabled && !scene.taa.enabled && render_scale >= 1.0f;
}
} // namespace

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

// Hashes for matching copies from one frame to the next.
u64 mix64(u64 x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

} // namespace

void GpuRenderer3D::match_copies(GpuView3D& view, bool history_usable, JobSystem* jobs, bool skinned) {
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
    GpuCopyHistory& now = view._taa_now;
    const GpuCopyHistory& last = view._taa_last;
    now.groups.clear();
    now.ids.clear();
    struct Group {
        u64 key;
        u32 first, count, past_first, past_count;
        u32 effect_first = ~0u, past_effect_first = ~0u;
        bool transparent = false;
        bool grid_made = false;
        f32 cell = 1.0f;
        std::unordered_multimap<u64, u32> grid; // last frame's copies' centres by cell (made only if needed)
    };
    std::vector<Group> groups;
    const u32 ref_count = static_cast<u32>(_refs.size());
    // By the mesh's serial, not its address: a mesh freed and another made in the same place would else inherit its
    // copies' past.
    const auto key_of_ref = [&](u32 r) {
        const auto& ref = _refs[r];
        u64 key = mix64(ref.mesh->serial * 2 + ref.scene);
        if (pass_of(ref.draw->material) != Pass::Opaque)
            (void)taa_material_hash(key, ref.draw->material, ref.draw->material.texture.backend().get());
        return key;
    };
    // Groups in order of first appearance. Found by sorting the keys, not by a map made anew each frame.
    std::vector<u32>& group_of = _taa_group_of; // first the first draw of the same group, then its group
    {
        _taa_keyed.resize(ref_count);
        for (u32 r = 0; r < ref_count; ++r) {
            _taa_keyed[r] = {key_of_ref(r), r};
        }
        std::sort(_taa_keyed.begin(), _taa_keyed.end());
        group_of.resize(ref_count);
        for (u32 i = 0; i < ref_count;) {
            u32 j = i;
            for (; j < ref_count && _taa_keyed[j].first == _taa_keyed[i].first; ++j) {
                group_of[_taa_keyed[j].second] = _taa_keyed[i].second;
            }
            i = j;
        }
        for (u32 r = 0; r < ref_count; ++r) {
            if (group_of[r] == r) { // the first of its group (a later draw's first is before it)
                const u32 id = static_cast<u32>(groups.size());
                groups.emplace_back(Group{key_of_ref(r), 0, 0, 0, 0});
                groups.back().transparent = pass_of(_refs[r].draw->material) != Pass::Opaque;
                group_of[r] = id;
            } else {
                group_of[r] = group_of[group_of[r]];
            }
            groups[group_of[r]].count += _refs[r].draw->count;
        }
    }
    u32 total = 0, effect_count = 0;
    for (Group& g : groups) {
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
    // Skinned copies: each copy's joints in the frame's (a place in `now.joints`), and where its past is, for the
    // joints of last frame to be found by the same match as its model matrix.
    now.joint_first.resize(skinned ? total : 0);
    if (skinned) {
        _taa_past.resize(total);
        _taa_prev_joint.resize(total);
    }
    // Each draw's first slot among its group's, and where the same place was last frame.
    _taa_copy_refs.resize(ref_count);
    {
        std::vector<u32> used(groups.size(), 0);
        for (u32 r = 0; r < ref_count; ++r) {
            const Group& g = groups[group_of[r]];
            const bool same_count = g.past_count == g.count;
            const auto offset = used[group_of[r]];
            _taa_copy_refs[r] = {g.first + offset, same_count ? g.past_first + offset : ~0u,
                                 g.transparent ? g.effect_first + offset : ~0u,
                                 same_count && g.past_effect_first != ~0u ? g.past_effect_first + offset : ~0u};
            used[group_of[r]] += _refs[r].draw->count;
        }
    }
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
    if (jobs && _tasks.size() > 2) {
        jobs->parallel_for(static_cast<i32>(_tasks.size() - 1), [&](i32 t) {
            for (u32 p = _tasks[static_cast<u32>(t)]; p < _tasks[static_cast<u32>(t) + 1]; ++p) {
                settle(_pieces[p]);
            }
        });
    } else {
        for (const Piece& piece : _pieces) {
            settle(piece);
        }
    }
    u32 flat = 0;
    for (u32 r = 0; r < ref_count; ++r) {
        const DrawRef& ref = _refs[r];
        Group& g = groups[group_of[r]];
        const bool known = g.past_first != ~0u;
        const bool same_count = known && g.past_count == g.count;
        for (u32 i = 0; i < ref.draw->count; ++i, ++flat) {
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
        for (u32 f = 0; f < total; ++f) {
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

namespace {
bool valid_local_maps(const LocalShadows3D& shadows, const Scene3D& scene) {
    const auto layers = shadows.depth.array_layers();
    if (!layers || layers > max_local_shadow_layers || shadows.depth.size().x != shadows.depth.size().y ||
        shadows.maps.size() > max_spot_shadow_maps + max_point_shadow_maps)
        return false;
    u32 occupied = 0, spots = 0, points = 0;
    for (std::size_t i = 0; i < shadows.maps.size(); ++i) {
        const auto& map = shadows.maps[i];
        const auto& source = map.source;
        const bool spot = source.kind == LocalShadowKind3D::Spot;
        if (!spot && source.kind != LocalShadowKind3D::Point)
            return false;
        if (source.light >= (spot ? scene.lights.spots.size() : scene.lights.points.size()) || !source.resolution ||
            source.resolution > static_cast<u32>(shadows.depth.size().x))
            return false;
        if ((spot && ++spots > max_spot_shadow_maps) || (!spot && ++points > max_point_shadow_maps))
            return false;
        for (std::size_t j = 0; j < i; ++j)
            if (source.kind == shadows.maps[j].source.kind && source.light == shadows.maps[j].source.light)
                return false;
        const u32 count = spot ? 1u : cube_faces;
        if (layers < count || source.first_layer > layers - count)
            return false;
        const u32 mask = ((1u << count) - 1) << source.first_layer;
        if (occupied & mask)
            return false;
        occupied |= mask;
        if (!std::isfinite(map.bias) || map.bias < 0 || !std::isfinite(map.normal_offset) || map.normal_offset < 0 ||
            !std::isfinite(map.softness) || map.softness < .25f || map.softness > 4 ||
            !std::isfinite(map.fade_distance) || map.fade_distance <= 0)
            return false;
        for (u32 face = 0; face < count; ++face) {
            const auto& v = map.projection[face];
            for (const auto value : v.view_projection.m)
                if (!std::isfinite(value))
                    return false;
            if (!std::isfinite(v.tan_half) || v.tan_half <= 0 || !std::isfinite(v.near_plane) || v.near_plane <= 0 ||
                !std::isfinite(v.far_plane) || v.far_plane <= v.near_plane)
                return false;
        }
    }
    return true;
}
} // namespace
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

namespace {
bool scene_has_soft_particles(const Scene3D& scene);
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

// P3c. Sorts (depth, index) pairs furthest first, stably (equal depths keep their order): a least-significant-digit
// radix sort on the depth's bits, flipped so that larger floats come first. 24,000 pairs take about 0.2 ms where
// std::sort took 1.5.
static void radix_sort_far_first(std::vector<std::pair<f32, u32>>& keys, std::vector<std::pair<f32, u32>>& scratch) {
    const std::size_t n = keys.size();
    if (n < 2) {
        return;
    }
    scratch.resize(n);
    const auto bits_of = [](f32 v) {
        u32 u;
        std::memcpy(&u, &v, sizeof(u));
        u = (u & 0x80000000u) ? ~u : (u | 0x80000000u); // ascending as floats
        return ~u;                                      // so descending first
    };
    std::vector<std::pair<f32, u32>>* from = &keys;
    std::vector<std::pair<f32, u32>>* to = &scratch;
    for (u32 pass = 0; pass < 3; ++pass) {
        const u32 shift = pass * 11u;
        std::array<u32, 2048> count{};
        for (const auto& k : *from) {
            ++count[(bits_of(k.first) >> shift) & 2047u];
        }
        u32 sum = 0;
        for (u32& c : count) {
            const u32 here = c;
            c = sum;
            sum += here;
        }
        for (const auto& k : *from) {
            (*to)[count[(bits_of(k.first) >> shift) & 2047u]++] = k;
        }
        std::swap(from, to);
    }
    if (from != &keys) {
        keys = *from; // three passes: the result is in the scratch
    }
}

// P3c. The frame's particle batches: the scene's draw_particles and the weather's layers (made here, from the clock and
// the camera), each culled against the camera's view, sorted back to front (alpha and premultiplied; additive and `sort
// = false` keep their order), written as GpuParticle3D into one storage buffer, batch after batch. The batches are then
// drawn far to near by their mean depth. Cost: O(sprites) for the tests, O(n log n) for the sort of each sorted batch,
// and the 64 bytes a sprite of the upload.
void GpuRenderer3D::prepare_weather(FrameCtx& ctx) {
    const Scene3D& scene = ctx.scene;
    const bool has_weather = scene.weather.active();
    // The weather's sprites are a function of the weather's numbers, the camera and the view's frustum (for the cull):
    // the last render's are kept while all of those are the same (a view drawn twice, a paused game, a photo mode; a
    // benchmark that renders one scene many times).
    std::vector<f32>& key = _weather_key_now;
    key.clear();
    if (has_weather) {
        const Weather3D& w = scene.weather;
        const auto put_f = [&](f32 v) { key.push_back(v); };
        const auto put_v = [&](Vec3f v) {
            put_f(v.x);
            put_f(v.y);
            put_f(v.z);
        };
        const auto put_u = [&](u64 v) {
            put_f(std::bit_cast<f32>(static_cast<u32>(v)));
            put_f(std::bit_cast<f32>(static_cast<u32>(v >> 32)));
        };
        for (const WeatherLayer3D* l : {&w.rain, &w.snow, &w.dust, &w.mist}) {
            for (const f32 v : {l->intensity,
                                static_cast<f32>(l->max_particles),
                                l->above,
                                l->fall_speed,
                                l->fall_variation,
                                l->wind_influence,
                                l->flutter,
                                l->flutter_rate,
                                l->size_min,
                                l->size_max,
                                l->edge_fade,
                                l->alpha,
                                l->splash,
                                l->splash_size,
                                l->splash_time,
                                l->look.stretch,
                                l->look.stretch_min,
                                l->look.softness,
                                l->look.ring,
                                l->look.soft ? 1.0f : 0.0f,
                                l->look.soft_distance,
                                l->look.lit,
                                l->look.receives_shadow ? 1.0f : 0.0f,
                                l->look.casts_shadow ? 1.0f : 0.0f,
                                l->look.shadow_cutoff,
                                l->look.fogged ? 1.0f : 0.0f,
                                l->look.sort ? 1.0f : 0.0f,
                                static_cast<f32>(static_cast<u32>(l->look.blend)),
                                static_cast<f32>(static_cast<u32>(l->look.facing)),
                                static_cast<f32>(l->look.atlas_columns),
                                static_cast<f32>(l->look.atlas_rows),
                                static_cast<f32>(l->look.atlas_frames),
                                l->look.blend_frames ? 1.0f : 0.0f}) {
                put_f(v);
            }
            put_v(l->box);
            put_f(l->colour.r);
            put_f(l->colour.g);
            put_f(l->colour.b);
            put_v(l->look.axis);
            put_u(reinterpret_cast<std::uintptr_t>(l->look.texture.backend().get()));
        }
        put_v(w.wind.direction);
        for (const f32 v : {w.wind.speed, w.wind.gust_strength, w.wind.gust_period, w.wind.gust_length,
                            w.wind.turbulence, w.wind.turbulence_length, w.has_ground ? 1.0f : 0.0f, w.ground_height,
                            static_cast<f32>(w.seed), scene.cull ? 1.0f : 0.0f}) {
            put_f(v);
        }
        put_u(std::bit_cast<u64>(w.time));
        put_v(scene.camera.position);
        for (const f32 v : ctx.view_projections[0].m) {
            put_f(v);
        }
    }
    const std::array weather_layers{&scene.weather.rain, &scene.weather.snow, &scene.weather.dust, &scene.weather.mist};
    const bool weather_casts = !ctx.surface_only && has_weather &&
                               std::any_of(weather_layers.begin(), weather_layers.end(),
                                           [](const auto* l) { return l->intensity > 0 && l->look.casts_shadow; });
    std::vector<GpuFrustum> caster_frustums;
    if (weather_casts && scene.cull) {
        const auto map = [&](const Mat4f& matrix) {
            key.insert(key.end(), std::begin(matrix.m), std::end(matrix.m));
            caster_frustums.push_back(frustum_of(matrix));
        };
        if (ctx.shadows) {
            if (ctx.cascades > 1)
                for (u32 c = 0; c < ctx.cascades; ++c)
                    map(ctx.plan.cascade[c].view_projection);
            else
                map(ctx.light_vp);
        }
        for (const auto& view : _local_views)
            if (view.wanted)
                map(view.view_projection);
    }
    const bool weather_kept = has_weather && key == _weather_key;
    if (!weather_kept) {
        _weather_sprites.clear();
        _weather_batches.clear();
        if (!has_weather) {
            _weather_key
                .clear(); // (a later render with the weather on makes them: nothing is kept for a key it matches)
        }
    }
    if (has_weather && !weather_kept) {
        JobSystem* jobs = _owner->_jobs;
        const ParallelFor3D parallel =
            jobs && jobs->worker_count() > 1
                ? ParallelFor3D{[jobs](i32 n, const std::function<void(i32)>& body) { jobs->parallel_for(n, body); }}
                : ParallelFor3D{};
        const GpuFrustum& view_frustum = ctx.frustums[0];
        const SphereTest3D in_view = scene.cull ? SphereTest3D{[&](Vec3f centre, f32 radius) {
            if (sphere_in(view_frustum, centre, radius))
                return true;
            return std::any_of(caster_frustums.begin(), caster_frustums.end(),
                               [&](const auto& frustum) { return sphere_in(frustum, centre, radius); });
        }}
                                                : SphereTest3D{};
        weather_sprites(scene.weather, scene.camera, _weather_sprites, _weather_batches, parallel, in_view);
        _weather_key = key;
    }
}

std::vector<GpuRenderer3D::ParticleSource> GpuRenderer3D::particle_sources(const Scene3D& scene) const {
    std::vector<ParticleSource> sources;
    sources.reserve(scene.particle_draws().size() + _weather_batches.size());
    for (const Scene3D::ParticleDraw& d : scene.particle_draws()) {
        u64 history = 1469598103934665603ull;
        const bool explicit_id = d.history_id != 0;
        taa_hash(history, explicit_id);
        taa_hash(history, explicit_id ? d.history_id : u64(sources.size()));
        sources.push_back({&d.look, scene.particle_sprites().data() + d.first, d.count, false, history});
    }
    for (const WeatherBatch3D& b : _weather_batches) {
        u64 history = 1469598103934665603ull;
        taa_hash(history, b.kind); // enum type and a salt keep weather outside immediate emitter IDs
        taa_hash(history, scene.weather.seed);
        const u64 salt = 0xa7be92cd17ull;
        taa_hash(history, salt);
        sources.push_back({&b.look, _weather_sprites.data() + b.first, b.count, true, history});
    }
    return sources;
}

void GpuRenderer3D::prepare_particle_casts(FrameCtx& ctx, std::span<const ParticleSource> sources) {
    const Scene3D& scene = ctx.scene;
    RenderDebugStats3D& stats = ctx.stats;
    // Casting uses a separate bounded stream, including off-camera sprites.
    // The colour stream below retains its existing cull/order and counters.
    const bool maps = ctx.shadows || ctx.moon_cascades > 0 || !_local_views.empty();
    if (maps && _capabilities.particle_shadows) {

        for (const ParticleSource& src : sources) {
            if (!src.look->casts_shadow || !src.count)
                continue;
            const u32 room = max_particles_a_frame - static_cast<u32>(_particle_cast_sprites.size());
            const u32 count = std::min(src.count, room);
            stats.particle_shadow_dropped += src.count - count;
            if (!count)
                continue;
            ParticleCastBatch batch;
            batch.look = *src.look;
            batch.first = static_cast<u32>(_particle_cast_sprites.size());
            batch.count = count;
            Vec3f lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
            for (u32 i = 0; i < count; ++i) {
                const auto& p = src.sprites[i];
                _particle_cast_sprites.push_back(p);
                const f32 r =
                    p.size * .75f +
                    (src.look->facing == ParticleFacing3D::Stretched ? length(particle_streak(p, *src.look)) : 0.0f);
                lo = {std::min(lo.x, p.position.x - r), std::min(lo.y, p.position.y - r),
                      std::min(lo.z, p.position.z - r)};
                hi = {std::max(hi.x, p.position.x + r), std::max(hi.y, p.position.y + r),
                      std::max(hi.z, p.position.z + r)};
            }
            batch.centre = (lo + hi) * .5f;
            batch.radius = length(hi - lo) * .5f;

            _particle_cast_batches.push_back(std::move(batch));
        }
        u32 submitted = u32(_particle_cast_sprites.size());
        for (const auto& system : scene.gpu_particle_draws()) {
            auto p = std::dynamic_pointer_cast<GpuParticles3D>(system.backend());
            if (!p || !p->desc.look.casts_shadow || !p->sprites->belongs_to(_device->handle()))
                continue;
            const u32 count = std::min(p->desc.max_particles, max_particles_a_frame - submitted);
            stats.particle_shadow_dropped += p->desc.max_particles - count;
            if (!count)
                continue;
            submitted += count;
            ParticleCastBatch batch;
            batch.look = p->desc.look;
            batch.gpu = p;
            batch.count = count;
            _particle_cast_batches.push_back(std::move(batch));
            _owner->_retained_particles.push_back(p);
        }
        if (!_particle_cast_batches.empty()) {
            if (!_particle_cast_sprites.empty())
                _particle_cast_idle = 0;

            // Cache keys need culled contents, but cached maps need neither
            // packed sprites nor a GPU upload. Packing follows cache selection.
            if (ctx.shadows) {
                if (ctx.cascades > 1)
                    for (u32 c = 0; c < ctx.cascades; ++c)
                        build_particle_cast_view(ctx, ctx.plan.cascade[c].view_projection, false);
                else
                    build_particle_cast_view(ctx, ctx.light_vp, false);
            }
            for (const auto& view : _local_views)
                if (view.wanted)
                    build_particle_cast_view(ctx, view.view_projection, false);
            stats.particle_shadow_submitted = submitted;
        }
    } else if (maps && !_capabilities.particle_shadows &&
               std::any_of(sources.begin(), sources.end(),
                           [](const auto& s) { return s.look->casts_shadow && s.count; })) {
        warn_once(_particle_shadows_warned, "3D: particle shadows are unavailable: particle casting disabled");
    }
}

u32 GpuRenderer3D::select_particles(FrameCtx& ctx, std::span<const ParticleSource> sources) {
    const Scene3D& scene = ctx.scene;
    RenderDebugStats3D& stats = ctx.stats;
    const bool maps = ctx.shadows || ctx.moon_cascades > 0 || !_local_views.empty();
    const GpuFrustum& frustum = ctx.frustums[0];
    const Vec3f eye = scene.camera.position;
    const Vec3f forward = scene.camera.forward();
    _particle_order.clear();
    _particle_source.clear();
    u32 submitted = 0, weather_count = 0, dropped = 0;
    for (u32 source = 0; source < sources.size(); ++source) {
        const auto& src = sources[source];
        submitted += src.count;
        weather_count += src.weather ? src.count : 0u;
        ParticleBatch batch;
        batch.look = *src.look;
        batch.texture = src.look->texture;
        batch.source = src.history;
        u64 look_key = 1469598103934665603ull;
        const auto& l = *src.look;
        taa_hash(look_key, l.facing);
        taa_hash(look_key, l.axis);
        taa_hash(look_key, l.stretch);
        taa_hash(look_key, l.stretch_min);
        taa_hash(look_key, l.softness);
        taa_hash(look_key, l.ring);
        taa_hash(look_key, l.atlas_columns);
        taa_hash(look_key, l.atlas_rows);
        taa_hash(look_key, l.atlas_frames);
        taa_hash(look_key, l.blend_frames);
        taa_hash(look_key, l.blend);
        taa_hash(look_key, l.lit);
        taa_hash(look_key, l.receives_shadow);
        const bool receiving_maps = l.receives_shadow && l.lit > 0 && maps && _capabilities.particle_shadows;
        taa_hash(look_key, receiving_maps);
        taa_hash(look_key, l.fogged);
        taa_hash(look_key, l.soft);
        taa_hash(look_key, l.soft_distance);
        // Lighting changes are resolved by colour/shadow rejection per pixel;
        // they never change a sprite's geometric history identity.
        batch.unstable = taa_texture_hash(look_key, l.texture.backend().get());
        batch.look_key = look_key;
        if (ctx.taa) {
            taa_hash(ctx.coverage_key, batch.source);
            taa_hash(ctx.coverage_key, look_key);
        }
        batch.first = static_cast<u32>(_particle_order.size());
        _particle_keys.clear();
        const bool stretched = src.look->facing == ParticleFacing3D::Stretched;
        for (u32 j = 0; j < src.count; ++j) {
            const ParticleSprite3D& p = src.sprites[j];
            // The quad's reach: its width, and for a streak its length too (a sphere that holds both).
            f32 radius = p.size * 0.75f;
            if (stretched) {
                radius += length(particle_streak(p, *src.look));
            }
            if (scene.cull && !sphere_in(frustum, p.position, radius)) {
                continue;
            }
            const f32 key = dot(p.position - eye, forward);
            _particle_keys.push_back({key, j});
        }
        if (_particle_keys.empty()) {
            continue;
        }
        const u32 room = max_particles_a_frame > _particle_order.size()
                             ? max_particles_a_frame - static_cast<u32>(_particle_order.size())
                             : 0u;
        if (_particle_keys.size() > room) {
            dropped += static_cast<u32>(_particle_keys.size()) - room;
            _particle_keys.resize(room);
            if (room == 0) {
                continue;
            }
        }
        if (src.look->sort) {
            // Furthest first; equal depths in the order they were given (a stable radix sort on the depth's bits: three
            // passes of 11 bits, O(n), and the same order every run).
            radix_sort_far_first(_particle_keys, _particle_scratch);
        }
        f64 depth_sum = 0.0;
        for (const auto& [key, j] : _particle_keys) {
            _particle_order.push_back(j);
            depth_sum += static_cast<f64>(key); // only admitted sprites contribute to the source's mean depth
        }
        batch.count = static_cast<u32>(_particle_keys.size());
        batch.depth = static_cast<f32>(depth_sum / static_cast<f64>(_particle_keys.size()));
        batch.soft = src.look->soft && src.look->soft_distance > 0.0f;
        _particle_batches.push_back(std::move(batch));
        _particle_source.push_back(src.sprites);
    }
    const u32 total = static_cast<u32>(_particle_order.size());
    if (dropped > 0) {
        warn_once(_particles_overflow_warned, "3D: more particles than a frame draws: the rest are dropped");
    }
    stats.particles_submitted = submitted;
    stats.weather_particles = weather_count;
    stats.particles_dropped = dropped;
    stats.particles_drawn = total;
    return total;
}

void GpuRenderer3D::match_particles(FrameCtx& ctx, u32 total) {
    const Scene3D& scene = ctx.scene;
    _particle_taa_idle = 0;
    constexpr u32 history_budget = 65536;
    auto& last = ctx.view->_taa_particles;
    const std::size_t slots = std::bit_ceil(std::max(std::size_t{2}, last.size() * 2));
    _particle_history_lookup.assign(slots, ~0u);
    const auto slot_of = [&](u64 source, u64 id) { return std::size_t(mix64(source ^ mix64(id))) & (slots - 1); };
    for (u32 i = 0; i < last.size(); ++i) {
        auto slot = slot_of(last[i].source, last[i].id);
        while (_particle_history_lookup[slot] != ~0u) {
            const auto& found = last[_particle_history_lookup[slot]];
            if (found.source == last[i].source && found.id == last[i].id)
                break;
            slot = (slot + 1) & (slots - 1);
        }
        if (_particle_history_lookup[slot] == ~0u)
            _particle_history_lookup[slot] = i;
    }
    const auto find = [&](u64 source, u64 id) -> const GpuView3D::ParticleHistory* {
        auto slot = slot_of(source, id);
        while (_particle_history_lookup[slot] != ~0u) {
            const auto& record = last[_particle_history_lookup[slot]];
            if (record.source == source && record.id == id)
                return &record;
            slot = (slot + 1) & (slots - 1);
        }
        return nullptr;
    };
    _particle_history_now.clear();
    struct Candidate {
        f32 distance;
        u32 batch, original;
    };
    std::vector<Candidate> candidates;
    if (total > history_budget)
        candidates.reserve(total);
    ensure_buffer(_particle_previous, total * 64u, min_particle_buffer,
                  SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ);
    const std::function<void(std::span<u8>)> previous = [&](std::span<u8> out) {
        u32 at = 0;
        for (u32 b = 0; b < _particle_batches.size(); ++b) {
            const auto& batch = _particle_batches[b];
            for (u32 n = 0; n < batch.count; ++n, ++at) {
                const u32 original = _particle_order[batch.first + n];
                const auto& p = _particle_source[b][original];
                const u64 id = p.id ? p.id : u64(original) + 1;
                const auto* before = find(batch.source, id);
                const auto quad = particle_quad(p, batch.look, scene.camera);
                const bool known =
                    !ctx.taa_reset && before && before->look == batch.look_key && !batch.unstable &&
                    std::abs(before->alpha - p.alpha) < .15f && std::abs(before->frame - p.frame) < 1 &&
                    (batch.look.blend_frames || std::floor(before->frame + .5f) == std::floor(p.frame + .5f)) &&
                    length_squared(before->centre - p.position) < std::max(1.f, p.size * p.size * 16) &&
                    std::abs(before->colour.r - p.colour.r) < .15f && std::abs(before->colour.g - p.colour.g) < .15f &&
                    std::abs(before->colour.b - p.colour.b) < .15f;
                f32 data[4][4];
                for (u32 c = 0; c < 4; ++c) {
                    const auto corner = known ? before->quad.corner[c] : quad.corner[c];
                    data[c][0] = corner.x;
                    data[c][1] = corner.y;
                    data[c][2] = corner.z;
                    data[c][3] = known ? 0.f : 1.f;
                }
                std::memcpy(out.data() + std::size_t(at) * 64, data, 64);
                const GpuView3D::ParticleHistory record{batch.source, id,       batch.look_key, quad,
                                                        p.position,   p.colour, p.alpha,        p.frame};
                if (total <= history_budget)
                    _particle_history_now.push_back(record);
                else
                    candidates.push_back({length_squared(p.position - scene.camera.position), b, original});
            }
        }
    };
    _device->upload_storage_buffer(_particle_previous->handle(), 0, total * 64u, nullptr, true, &previous);
    if (!candidates.empty()) {
        const auto less = [](const Candidate& a, const Candidate& b) {
            return std::tuple{a.distance, a.batch, a.original} < std::tuple{b.distance, b.batch, b.original};
        };
        std::nth_element(candidates.begin(), candidates.begin() + history_budget, candidates.end(), less);
        for (u32 i = 0; i < history_budget; ++i) {
            const auto c = candidates[i];
            const auto& batch = _particle_batches[c.batch];
            const auto& sprite = _particle_source[c.batch][c.original];
            _particle_history_now.push_back({batch.source, sprite.id ? sprite.id : u64(c.original) + 1, batch.look_key,
                                             particle_quad(sprite, batch.look, scene.camera), sprite.position,
                                             sprite.colour, sprite.alpha, sprite.frame});
        }
    }
}

void GpuRenderer3D::upload_particles(FrameCtx& ctx, u32 total) {
    const u32 bytes = total * static_cast<u32>(sizeof(GpuParticle3D));
    const std::function<void(std::span<u8>)> fill = [&](std::span<u8> out) {
        u32 at = 0;
        for (std::size_t b = 0; b < _particle_batches.size(); ++b) {
            const ParticleBatch& batch = _particle_batches[b];
            const ParticleSprite3D* src = _particle_source[b];
            for (u32 n = 0; n < batch.count; ++n) {
                const ParticleSprite3D& p = src[_particle_order[batch.first + n]];
                const GpuParticle3D g = pack_particle(p);
                if (ctx.taa)
                    taa_hash(ctx.coverage_key, g);
                std::memcpy(out.data() + static_cast<std::size_t>(at) * sizeof(GpuParticle3D), &g, sizeof(g));
                ++at;
            }
        }
    };
    _device->upload_storage_buffer(_particle_buffer->handle(), 0, bytes, nullptr, /*cycle=*/true, &fill);
}

void GpuRenderer3D::prepare_particles(FrameCtx& ctx) {
    const Scene3D& scene = ctx.scene;
    RenderDebugStats3D& stats = ctx.stats;
    _particle_batches.clear();
    if (!ctx.surface_only) {
        _particle_history_now.clear();
        if (++_particle_taa_idle >= _release_after) {
            _particle_previous.reset();
            std::vector<u32>().swap(_particle_history_lookup);
            decltype(_particle_history_now)().swap(_particle_history_now);
            _particle_taa_idle = _release_after;
        }
        _particle_cast_batches.clear();
        _particle_cast_views.clear();
        _particle_cast_sprites.clear();
        _particle_cast_order.clear();
        if (_particle_cast_buffer && ++_particle_cast_idle >= _release_after) {
            _particle_cast_buffer.reset();
            std::vector<ParticleSprite3D>().swap(_particle_cast_sprites);
            std::vector<u32>().swap(_particle_cast_order);
        }
        stats.particle_shadow_bytes = _particle_cast_buffer ? _particle_cast_buffer->size() : 0;
    }
    ctx.particles = false;
    if (scene.particle_draws().empty() && scene.gpu_particle_draws().empty() && !scene.weather.active()) {
        ctx.view->_taa_particles.clear();
        return;
    }
    if (!_particles_available) {
        warn_once(_particles_warned,
                  "3D: particles asked for, but this device's shaders for them were not made: not drawn");
        return;
    }
    const auto started = std::chrono::steady_clock::now();
    prepare_weather(ctx);
    const auto sources = particle_sources(scene);
    if (!ctx.surface_only)
        prepare_particle_casts(ctx, sources);
    const u32 total = select_particles(ctx, sources);
    if (total == 0 && scene.gpu_particle_draws().empty()) {
        ctx.view->_taa_particles.clear();
        stats.particle_cpu_ms =
            std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - started).count();
        return;
    }
    const u32 bytes = total * static_cast<u32>(sizeof(GpuParticle3D));
    if (total) {
        ensure_buffer(_particle_buffer, bytes, min_particle_buffer,
                      SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ);
        if (ctx.taa)
            match_particles(ctx, total);
        upload_particles(ctx, total);
    } else {
        ctx.view->_taa_particles.clear();
    }
    u32 slots = total;
    for (const auto& system : scene.gpu_particle_draws()) {
        auto p = std::dynamic_pointer_cast<GpuParticles3D>(system.backend());
        if (!p || !p->sprites->belongs_to(_device->handle()))
            continue;
        // A sorted emitter takes part by the slots that may hold a particle (the rest of its ring is dead: not
        // gathered, not sorted, not drawn); past the frame's budget, or unsorted, by its whole ring.
        const u32 live = p->live_slots();
        const bool windowed =
            p->desc.look.sort && live < p->desc.max_particles && live <= max_particles_a_frame - slots;
        if (windowed && !live)
            continue;
        const u32 wanted = windowed ? live : p->desc.max_particles;
        const u32 count = std::min(wanted, max_particles_a_frame - slots);
        stats.particles_submitted += wanted;
        stats.particles_dropped += wanted - count;
        if (!count)
            continue;
        if (!windowed && count < p->desc.max_particles)
            prepare_gpu_particle_order(p, scene.camera, ctx.frustums[0], scene.cull);
        slots += count;
        stats.gpu_particle_slots += count;
        ++stats.gpu_particle_batches;
        stats.gpu_particle_bytes += p->state->size() + p->sprites->size() + (p->order ? p->order->size() : 0);
        ParticleBatch batch;
        batch.gpu = p;
        batch.look = p->desc.look;
        batch.texture = batch.look.texture;
        batch.count = count;
        if (windowed)
            batch.ring_first = (p->next + p->desc.max_particles - live) % p->desc.max_particles;
        batch.windowed = windowed;
        batch.soft = batch.look.soft && batch.look.soft_distance > 0;
        batch.depth = dot(p->origin - scene.camera.position, scene.camera.forward());
        if (ctx.taa) {
            taa_hash(ctx.coverage_key, p->serial);
            taa_hash(ctx.coverage_key, p->revision);
            auto& histories = ctx.view->_taa_gpu_particles;
            auto prior =
                std::find_if(histories.begin(), histories.end(), [&](const auto& h) { return h->source.lock() == p; });
            if (prior == histories.end()) {
                auto h = std::make_shared<GpuView3D::GpuParticleHistory>();
                h->source = p;
                h->samples = std::make_shared<GpuDataBuffer>(_device->create_buffer(
                    SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ, nullptr,
                    p->sprites->size()));
                histories.push_back(std::move(h));
                prior = histories.end() - 1;
            }
            batch.gpu_history = *prior;
            u64 texture_key = 1469598103934665603ull;
            batch.unstable = taa_texture_hash(texture_key, batch.texture.backend().get());
            batch.look_key = texture_key;
            batch.gpu_history_known =
                (*prior)->valid && !ctx.taa_reset && !batch.unstable && (*prior)->texture_key == texture_key;
            _owner->_retained_buffers.push_back((*prior)->samples);
        }
        _particle_batches.push_back(std::move(batch));
        _owner->_retained_particles.push_back(p);
    }
    stats.particles_drawn = slots;
    // Main composition orders individual sprites together with mesh copies.
    ctx.particles = true;
    stats.particle_cpu_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - started).count();
}

void GpuRenderer3D::prepare_particle_composition(FrameCtx& ctx) {
    const bool wanted = std::any_of(_particle_batches.begin(), _particle_batches.end(),
                                    [](const auto& b) { return b.gpu && b.look.sort; });
    if (!wanted) {
        if (++_composition_idle == _release_after) {
            _composition_atlas.reset();
            _composition_images.clear();
            _composition_rects.clear();
            for (auto* b : {&_composition_current, &_composition_previous, &_composition_order, &_composition_looks,
                            &_composition_mips, &_composition_anchors, &_composition_arguments})
                b->reset();
        }
        return;
    }
    _composition_idle = 0;
    _composition_active = true;
    _composition_batches.clear();
    _composition_look_data.clear();
    std::vector<Texture> textures;
    for (const auto& b : _particle_batches)
        if (b.look.sort && b.texture &&
            texture_binding(b.texture, Wrap3D::Clamp, Wrap3D::Clamp).texture != _owner->_white.handle() &&
            std::find(textures.begin(), textures.end(), b.texture) == textures.end())
            textures.push_back(b.texture);
    prepare_particle_atlas(textures, _owner->_color_texture_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM);
    const auto light = particle_light_tint(ctx.scene.lights);
    for (u32 b = 0; b < _particle_batches.size(); ++b) {
        auto& batch = _particle_batches[b];
        if (!batch.look.sort)
            continue;
        batch.composed = true;
        _composition_batches.push_back(b);
        const auto& l = batch.look;
        CompositionLook data{};
        const auto axis = length_squared(l.axis) > 0 ? normalize(l.axis) : Vec3f{0, 1, 0};
        put(data.axis, axis, f32(static_cast<u32>(l.facing)));
        const u32 columns = std::max(l.atlas_columns, 1u), rows = std::max(l.atlas_rows, 1u);
        const u32 frames = l.atlas_frames ? std::min(l.atlas_frames, columns * rows) : columns * rows;
        put(data.atlas, {f32(columns), f32(rows), f32(frames)}, l.blend_frames ? 1.f : 0.f);
        f32 filter = 0;
        if (const auto* t = dynamic_cast<const GpuTextureBackend*>(l.texture.backend().get())) {
            filter = t->scale_mode() == ScaleMode::Nearest ? 0.f : t->scale_mode() == ScaleMode::Mipmapped ? 2.f : 1.f;
        }
        put(data.stretch, {l.stretch, l.stretch_min, l.fogged ? 1.f : 0.f}, filter);
        const f32 lit = std::clamp(l.lit, 0.f, 1.f);
        put_color(data.tint, mix(LinearRgb{1, 1, 1}, light, lit), lit);
        put(data.disc, {l.softness, l.ring, batch.soft ? l.soft_distance : 0.f}, l.receives_shadow ? 1.f : 0.f);
        data.flags[0] = f32(static_cast<u32>(l.blend));
        data.flags[1] = l.texture && std::find(textures.begin(), textures.end(), l.texture) != textures.end();
        if (data.flags[1] > .5f) {
            const auto at = std::find(textures.begin(), textures.end(), l.texture) - textures.begin();
            data.flags[2] = f32(_composition_images[at].first_mip);
            data.flags[3] = f32(_composition_images[at].levels);
        } else
            data.flags[3] = 1;
        data.range[0] = _composition_count;
        _composition_count += batch.count;
        data.range[1] = _composition_count;
        data.range[2] = (batch.gpu ? batch.gpu_history_known : ctx.taa) ? 1u : 0u;
        const bool mapped = l.receives_shadow && (ctx.shadows || ctx.moon_cascades || !_local_views.empty());
        if (lit > 0 && (mapped || !ctx.chosen.empty() || ctx.lu.counts[0] > 0))
            data.range[2] |= 2u;
        data.range[3] = bool(batch.gpu);
        const auto& before = batch.gpu_history ? batch.gpu_history->camera : ctx.scene.camera;
        put(data.right, before.right(), 0);
        put(data.up, before.up(), 0);
        put(data.eye, before.position, before.projection == Projection3D::Orthographic ? 1.f : 0.f);
        put(data.forward, before.forward(), 0);
        _composition_look_data.push_back(data);
    }
    static_assert(sizeof(CompositionLook) == 176);
    const auto readwrite = SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE |
                           SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ;
    const u32 padded = std::bit_ceil(_composition_count);
    composition_buffer(_composition_current, _composition_count * 64u, readwrite);
    composition_buffer(_composition_previous, ctx.taa ? _composition_count * 64u : 16u, readwrite);
    composition_buffer(_composition_order, padded * 8u, readwrite);
    composition_buffer(_composition_looks, u32(_composition_look_data.size() * sizeof(CompositionLook)),
                       SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ | SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ);
    _device->upload_storage_buffer(_composition_looks->buffer().handle(), 0,
                                   u32(_composition_look_data.size() * sizeof(CompositionLook)),
                                   _composition_look_data.data(), true);
    _owner->ensure_frame();
    _owner->flush_to_frame();
    auto* commands = _owner->_frame->command_buffer();
    const SDL_GPUStorageBufferReadWriteBinding outputs[]{{_composition_current->buffer().handle(), false},
                                                         {_composition_previous->buffer().handle(), false}};
    for (u32 i = 0; i < _composition_batches.size(); ++i) {
        const auto& batch = _particle_batches[_composition_batches[i]];
        auto* current = batch.gpu ? batch.gpu->sprites->handle() : _particle_buffer->handle();
        auto* prior = ctx.taa
                          ? (batch.gpu ? batch.gpu_history->samples->buffer().handle() : _particle_previous->handle())
                          : current;
        const bool sorted = batch.gpu && !batch.windowed && batch.count < batch.gpu->desc.max_particles;
        auto* order = sorted ? batch.gpu->order->buffer().handle() : current;
        SDL_GPUBuffer* inputs[]{current, prior, order};
        const u32 params[]{batch.windowed ? batch.ring_first : batch.first,
                           _composition_look_data[i].range[0],
                           batch.count,
                           u32(sorted),
                           u32(ctx.taa),
                           batch.gpu ? u32(batch.gpu_history_known) : u32(ctx.taa),
                           u32(bool(batch.gpu)),
                           batch.windowed ? batch.gpu->desc.max_particles : 0u};
        auto* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, outputs, 2);
        if (!pass)
            throw std::runtime_error("particle composition gather could not begin");
        SDL_BindGPUComputePipeline(pass, _composition_gather);
        SDL_BindGPUComputeStorageBuffers(pass, 0, inputs, 3);
        SDL_PushGPUComputeUniformData(commands, 0, params, sizeof(params));
        SDL_DispatchGPUCompute(pass, (batch.count + 63) / 64, 1, 1);
        SDL_EndGPUComputePass(pass);
    }
    struct Keys {
        f32 eye[4], forward[4], planes[7][4];
        u32 counts[4];
    } keys{};
    static_assert(sizeof(Keys) == 160);
    put(keys.eye, ctx.scene.camera.position, 0);
    put(keys.forward, ctx.scene.camera.forward(), 0);
    std::memcpy(keys.planes, ctx.frustums[0].planes.data(), sizeof(keys.planes));
    keys.counts[0] = _composition_count;
    keys.counts[1] = padded;
    keys.counts[2] = ctx.scene.cull ? ctx.frustums[0].count : 0;
    keys.counts[3] = u32(_composition_batches.size());
    SDL_GPUStorageBufferReadWriteBinding output{_composition_order->buffer().handle(), false};
    auto* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, &output, 1);
    if (!pass)
        throw std::runtime_error("particle composition key pass could not begin");
    SDL_BindGPUComputePipeline(pass, _composition_keys);
    SDL_GPUBuffer* sources[]{_composition_current->buffer().handle(), _composition_looks->buffer().handle()};
    SDL_BindGPUComputeStorageBuffers(pass, 0, sources, 2);
    SDL_PushGPUComputeUniformData(commands, 0, &keys, sizeof(keys));
    SDL_DispatchGPUCompute(pass, (padded + 255) / 256, 1, 1);
    SDL_EndGPUComputePass(pass);
    for (u32 width = 512; width <= padded; width *= 2) {
        const auto merge = [&](u32 stride) {
            auto* p = SDL_BeginGPUComputePass(commands, nullptr, 0, &output, 1);
            if (!p)
                throw std::runtime_error("particle composition merge could not begin");
            SDL_BindGPUComputePipeline(p, _particle_order_merge);
            const u32 params[]{padded, width, stride, 0};
            SDL_PushGPUComputeUniformData(commands, 0, params, sizeof(params));
            SDL_DispatchGPUCompute(p, (padded + 255) / 256, 1, 1);
            SDL_EndGPUComputePass(p);
        };
        for (u32 stride = width / 2; stride >= 256; stride /= 2)
            merge(stride);
        merge(0);
    }
}

void GpuRenderer3D::order_particle_composition(FrameCtx& ctx) {
    struct Anchor {
        u32 depth, boundary;
    };
    std::vector<Anchor> anchors;
    for (const auto& item : _main_order) {
        if (item.scene != 0 || !item.transparent)
            continue;
        const u32 bits = std::bit_cast<u32>(item.depth);
        u32 boundary = 0;
        if (item.particle)
            for (u32 i = 0; i < _composition_batches.size() && _composition_batches[i] < item.ref; ++i)
                boundary = _composition_look_data[i].range[1];
        anchors.push_back({bits & 0x80000000u ? ~bits : bits ^ 0x80000000u, boundary});
    }
    _composition_segments = u32(anchors.size()) + 1;
    composition_buffer(_composition_anchors, u32(anchors.size() * sizeof(Anchor)),
                       SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ);
    composition_buffer(_composition_arguments, _composition_segments * 16u,
                       SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_BUFFERUSAGE_INDIRECT);
    if (!anchors.empty())
        _device->upload_storage_buffer(_composition_anchors->buffer().handle(), 0, u32(anchors.size() * sizeof(Anchor)),
                                       anchors.data(), true);
    _owner->ensure_frame();
    _owner->flush_to_frame();
    auto* commands = _owner->_frame->command_buffer();
    SDL_GPUStorageBufferReadWriteBinding output{_composition_arguments->buffer().handle(), false};
    auto* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, &output, 1);
    if (!pass)
        throw std::runtime_error("particle composition argument pass could not begin");
    SDL_BindGPUComputePipeline(pass, _composition_args);
    SDL_GPUBuffer* inputs[]{_composition_order->buffer().handle(), _composition_anchors->buffer().handle()};
    SDL_BindGPUComputeStorageBuffers(pass, 0, inputs, 2);
    const u32 params[]{_composition_count, u32(anchors.size()), 0, 0};
    SDL_PushGPUComputeUniformData(commands, 0, params, sizeof(params));
    SDL_DispatchGPUCompute(pass, (_composition_segments + 63) / 64, 1, 1);
    SDL_EndGPUComputePass(pass);
    _main_transparent.clear();
    u32 segment = 0;
    bool ended = false;
    const auto append = [&] { _main_transparent.push_back({~0u, segment++, 0, 0, 0, true, true}); };
    for (const auto& item : _main_order) {
        if (item.scene != 0 && !ended) {
            append();
            ended = true;
        }
        if (item.scene == 0 && item.transparent)
            append();
        _main_transparent.push_back(item);
    }
    if (!ended)
        append();
    _main_order.swap(_main_transparent);
    _main_transparent.clear();
    ctx.stats.particle_composition_segments = _composition_segments;
    for (const auto& b : {_composition_current, _composition_previous, _composition_order, _composition_looks,
                          _composition_mips, _composition_anchors, _composition_arguments})
        ctx.stats.particle_composition_bytes += b ? b->size() : 0;
    ctx.stats.particle_composition_bytes +=
        u64(_composition_atlas->size().x) * _composition_atlas->size().y * _composition_atlas->array_layers() * 8;
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::particle_composition_pipeline(SDL_GPUTextureFormat format, u32 samples,
                                                                      bool reactive) const {
    return _owner->_pipelines.get(
        GpuPipelineKey{.vertex = _composition_vertex.handle(),
                       .fragment = (reactive ? _composition_reactive : _composition_fragment).handle(),
                       .blend = reactive ? GpuBlendMode::Replace : GpuBlendMode::Premultiplied,
                       .format = format,
                       .layout = GpuVertexLayout::None,
                       .depth_stencil = _depth_format,
                       .depth = GpuDepthTest::Test,
                       .cull = GpuCull::None,
                       .samples = sample_count(samples),
                       .write_mask = SDL_GPUColorComponentFlags(
                           reactive ? SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_B | SDL_GPU_COLORCOMPONENT_A
                                    : SDL_GPU_COLORCOMPONENT_R | SDL_GPU_COLORCOMPONENT_G | SDL_GPU_COLORCOMPONENT_B |
                                          SDL_GPU_COLORCOMPONENT_A)});
}

void GpuRenderer3D::draw_particle_composition(FrameCtx& ctx, SDL_GPURenderPass* pass, bool reactive, u32 segment) {
    const auto& scene = ctx.scene;
    auto* view = ctx.view;
    auto* pipeline =
        particle_composition_pipeline(ctx.taa ? hdr_format : view->_format, ctx.taa ? 1u : view->_samples, reactive);
    if (!pipeline)
        return;
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_GPUBuffer* vertex[]{_composition_current->buffer().handle(), _composition_previous->buffer().handle(),
                            _composition_order->buffer().handle(), _composition_looks->buffer().handle()};
    SDL_BindGPUVertexStorageBuffers(pass, 0, vertex, 4);
    SDL_GPUBuffer* fragment[]{_composition_looks->buffer().handle(), _composition_mips->buffer().handle()};
    SDL_BindGPUFragmentStorageBuffers(pass, 0, fragment, 2);
    ParticleDrawUniforms v{};
    std::memcpy(v.view_projection, ctx.drawn[0].m, sizeof(v.view_projection));
    put_clip(v.clip, scene.camera);
    put(v.right, scene.camera.right(), 0);
    put(v.up, scene.camera.up(), 0);
    put(v.eye, scene.camera.position, scene.camera.projection == Projection3D::Orthographic ? 1.f : 0.f);
    put(v.forward, scene.camera.forward(), 0);
    put(v.sun_direction, normalize(scene.lights.sun.direction), 0);
    put_color(v.sun_light, scene.lights.sun.color, 0);
    v.first[0] = u32(_composition_batches.size());
    v.first[1] = ctx.taa;
    v.first[2] = ctx.fog;
    if (ctx.fog) {
        // (As the ordinary path, draw_particles: the fog as the clouds leave it.)
        fill_fog(v.fog, ctx.fog_look, ctx.fog_sky, scene.camera.projection == Projection3D::Orthographic);
        v.fog.view[2] = ctx.fog_sun || ctx.fog_volume_sun ? 1.f : 0.f;
        fill_atmosphere(v.sky, ctx.fog_sky, scene.lights.sun.direction);
        if (v.fog.colour[3] > .5f)
            _fog_table.update(ctx.fog_sky, scene.lights.sun.direction);
    }
    SDL_PushGPUVertexUniformData(ctx.commands, 0, &v, sizeof(v));
    SDL_PushGPUVertexUniformData(ctx.commands, 1, _fog_table.values.data(), sizeof(_fog_table.values));
    const std::array<Mat4f, 2> temporal{ctx.view_projections[0], view->_taa_prior[0]};
    SDL_PushGPUVertexUniformData(ctx.commands, 2, temporal.data(), sizeof(temporal));
    const GpuTexture* soft = ctx.particle_depth                   ? ctx.particle_depth
                             : ctx.prepass_ran && view->_ao_depth ? &view->_ao_depth
                                                                  : nullptr;
    ParticleFragUniforms f{};
    f.tint[3] = ctx.shadow_changed ? 1.f : 0.f;
    f.flags[0] = output_flag(!ctx.taa && view->_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM,
                             view->_options.compress && !view->_hdr);
    f.flags[1] = f32(_lod_bias) / 16.f;
    f.flags[2] = _owner->_color_texture_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM ? 1.f : 0.f;
    f.disc[3] = f32(_anisotropy);
    f.flags[3] = soft && _soft_particles_available ? 1.f : 0.f;
    const auto un = unproject_coefficients(scene.camera.projection_matrix(ctx.aspect));
    std::memcpy(f.unproject, un.zw, sizeof(f.unproject));
    SDL_PushGPUFragmentUniformData(ctx.commands, 0, &f, sizeof(f));
    push_frame_uniforms(ctx, 0, 1, !reactive);
    push_local_lights(ctx, 0, 2);
    const SDL_GPUTextureSamplerBinding samplers[]{
        {_composition_atlas->texture().handle(), _owner->_sampler_mipmapped},
        {soft ? soft->handle() : _owner->_white.handle(), _point_sampler},
        {ctx.shadows ? ctx.sun_depth->handle() : _no_shadow.handle(), _compare_sampler},
        {ctx.local_depth                                                                  ? ctx.local_depth->handle()
         : !ctx.surface_only && ctx.lights_variant && _local_map && !_local_views.empty() ? _local_map.handle()
                                                                                          : _no_shadow.handle(),
         _compare_sampler},
        {ctx.moon_cascades > 0 && _moon_map ? _moon_map.handle() : _no_shadow.handle(), _compare_sampler}};
    SDL_BindGPUFragmentSamplers(pass, 0, samplers, 5);
    _owner->retain(Texture{_composition_atlas});
    for (const auto& image : _composition_images) {
        _owner->retain(image.texture);
        static_cast<const GpuTextureBackend*>(image.texture.backend().get())->mark_material_read(_owner->_frame_serial);
    }
    SDL_DrawGPUPrimitivesIndirect(pass, _composition_arguments->buffer().handle(), segment * 16u, 1);
    if (reactive) {
        ++ctx.stats.taa_reactive_draws;
    } else {
        ++ctx.stats.particle_batches;
        ++ctx.stats.draws;
        if (soft)
            ++ctx.stats.particle_soft;
    }
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::particle_cast_pipeline() const {
    if (!_capabilities.particle_shadows || !_particle_cast_shader)
        return nullptr;
    return _owner->_pipelines.get(GpuPipelineKey{.vertex = _particle_vertex_shader.handle(),
                                                 .fragment = _particle_cast_shader.handle(),
                                                 .blend = GpuBlendMode::Replace,
                                                 .layout = GpuVertexLayout::None,
                                                 .depth_stencil = _shadow_format,
                                                 .depth = GpuDepthTest::TestWrite,
                                                 .cull = GpuCull::None,
                                                 .depth_only = true});
}

const GpuRenderer3D::ParticleCastView* GpuRenderer3D::particle_cast_view(const Mat4f& matrix) const {
    for (const auto& view : _particle_cast_views)
        if (std::memcmp(view.matrix.m, matrix.m, sizeof(matrix.m)) == 0)
            return &view;
    return nullptr;
}

const GpuRenderer3D::ParticleCastView& GpuRenderer3D::build_particle_cast_view(FrameCtx& ctx, const Mat4f& matrix,
                                                                               bool pack) {
    auto* found = const_cast<ParticleCastView*>(particle_cast_view(matrix));
    if (found && (!pack || found->packed))
        return *found;
    // Every map is registered before cache decisions and before any upload.
    // Draw-time lookup can never append a new view or grow the packed stream.
    auto& view = found ? *found : _particle_cast_views.emplace_back();
    view.matrix = matrix;
    view.packed = pack;
    const auto frustum = frustum_of(matrix);
    // A hard cap per map, including each point-light face. Selection is stable
    // submission order and independent of camera visibility or colour budgets.
    constexpr u32 budget = 16384;
    u32 used = 0, dropped = 0;
    u64 key = 1469598103934665603ull;
    for (u32 b = 0; b < _particle_cast_batches.size(); ++b) {
        const auto& batch = _particle_cast_batches[b];
        if (!batch.gpu && !sphere_in(frustum, batch.centre, batch.radius))
            continue;
        const auto& l = batch.look;
        bool selected = false;
        if (batch.gpu) {
            // Capacity slots remain on the GPU; raster clipping and intrinsic
            // opacity reject invisible quads. Keep the existing per-map budget.
            const u32 count = std::min(batch.count, budget - used);
            dropped += batch.count - count;
            selected = count > 0;
            if (count) {
                if (pack)
                    view.ranges.push_back({b, 0, count});
                used += count;
                taa_hash(key, batch.gpu->serial);
                taa_hash(key, batch.gpu->revision);
                taa_hash(key, ctx.scene.camera.position);
                taa_hash(key, ctx.scene.camera.right());
                taa_hash(key, ctx.scene.camera.up());
                taa_hash(key, ctx.scene.camera.forward());
                taa_hash(key, ctx.scene.camera.projection);
            }
        } else
            for (u32 i = 0; i < batch.count; ++i) {
                const auto& p = _particle_cast_sprites[batch.first + i];
                const f32 radius =
                    p.size * .75f + (l.facing == ParticleFacing3D::Stretched ? length(particle_streak(p, l)) : 0.f);
                if (!sphere_in(frustum, p.position, radius))
                    continue;
                if (used == budget) {
                    ++dropped;
                    continue;
                }
                selected = true;
                if (pack) {
                    if (view.ranges.empty() || view.ranges.back().batch != b)
                        view.ranges.push_back({b, static_cast<u32>(_particle_cast_order.size()), 0});
                    ++view.ranges.back().count;
                    _particle_cast_order.push_back(batch.first + i);
                }
                ++used;
                taa_hash(key, particle_quad(p, l, ctx.scene.camera));
                taa_hash(key, p.alpha);
                taa_hash(key, p.velocity);
                taa_hash(key, p.frame);
            }
        if (!selected)
            continue;
        taa_hash(key, l.facing);
        taa_hash(key, l.axis);
        taa_hash(key, l.stretch);
        taa_hash(key, l.stretch_min);
        taa_hash(key, l.softness);
        taa_hash(key, l.ring);
        taa_hash(key, l.shadow_cutoff);
        taa_hash(key, l.atlas_columns);
        taa_hash(key, l.atlas_rows);
        taa_hash(key, l.atlas_frames);
        taa_hash(key, l.blend_frames);
        view.unstable |= taa_texture_hash(key, l.texture.backend().get());
    }
    if (!pack)
        ctx.stats.particle_shadow_map_dropped += dropped;
    view.key = used ? key : 0;
    return view;
}

void GpuRenderer3D::upload_particle_casts(FrameCtx& ctx) {
    if (_particle_cast_batches.empty())
        return;
    if (ctx.shadows && !ctx.sun_shadow_cached) {
        if (ctx.cascades > 1)
            for (u32 c = 0; c < ctx.cascades; ++c)
                build_particle_cast_view(ctx, ctx.plan.cascade[c].view_projection, true);
        else
            build_particle_cast_view(ctx, ctx.light_vp, true);
    }
    for (const auto& view : _local_views)
        if (view.drawn)
            build_particle_cast_view(ctx, view.view_projection, true);
    const auto count = u32(_particle_cast_order.size());
    if (!count)
        return;
    const auto bytes = count * u32(sizeof(GpuParticle3D));
    ensure_buffer(_particle_cast_buffer, bytes, min_particle_buffer);
    const std::function<void(std::span<u8>)> fill = [&](std::span<u8> out) {
        for (u32 i = 0; i < count; ++i) {
            const auto packed = pack_particle(_particle_cast_sprites[_particle_cast_order[i]]);
            std::memcpy(out.data() + std::size_t(i) * sizeof(packed), &packed, sizeof(packed));
        }
    };
    _device->upload_storage_buffer(_particle_cast_buffer->handle(), 0, bytes, nullptr, true, &fill);
    ctx.stats.particle_shadow_uploaded_bytes = bytes;
    ctx.stats.particle_shadow_bytes = _particle_cast_buffer->size();
}

bool GpuRenderer3D::draw_particle_shadows(FrameCtx& ctx, SDL_GPURenderPass* pass, const Mat4f& light_view, bool local,
                                          u32 cascade, Vec4f clip) {
    if (_particle_cast_batches.empty())
        return true;
    auto* pipeline = particle_cast_pipeline();
    if (!pipeline)
        return false;
    const auto* selected = particle_cast_view(light_view);
    if (!selected)
        return false;
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_PushGPUVertexUniformData(ctx.commands, 1, _fog_table.values.data(), sizeof(_fog_table.values));
    const auto& camera = ctx.scene.camera;
    ParticleDrawUniforms v{};
    std::memcpy(v.view_projection, light_view.m, sizeof(v.view_projection));
    std::copy_n(&clip.x, 4, v.clip);
    put(v.right, camera.right(), 0);
    put(v.up, camera.up(), 0);
    put(v.eye, camera.position, camera.projection == Projection3D::Orthographic ? 1.0f : 0.0f);
    put(v.forward, camera.forward(), 0);
    for (const auto& range : selected->ranges) {
        const auto& batch = _particle_cast_batches[range.batch];
        auto* storage = batch.gpu ? batch.gpu->sprites->handle() : _particle_cast_buffer->handle();
        SDL_BindGPUVertexStorageBuffers(pass, 0, &storage, 1);
        const auto& l = batch.look;
        const auto axis = length_squared(l.axis) > 0 ? normalize(l.axis) : Vec3f{0, 1, 0};
        put(v.axis, axis, static_cast<f32>(static_cast<u32>(l.facing)));
        const u32 columns = std::max(l.atlas_columns, 1u), rows = std::max(l.atlas_rows, 1u);
        const u32 frames = l.atlas_frames > 0 ? std::min(l.atlas_frames, columns * rows) : columns * rows;
        put(v.atlas, {f32(columns), f32(rows), f32(frames)}, l.blend_frames ? 1.0f : 0.0f);
        put(v.stretch, {l.stretch, l.stretch_min, 0}, 0);
        v.first[0] = range.first;
        SDL_PushGPUVertexUniformData(ctx.commands, 0, &v, sizeof(v));
        const auto picture = texture_binding(l.texture, Wrap3D::Clamp, Wrap3D::Clamp);
        ParticleFragUniforms f{};
        f.flags[3] = picture.texture != _owner->_white.handle() ? 1.0f : 0.0f;
        f.disc[0] = l.softness;
        f.disc[1] = l.ring;
        f.disc[3] = std::isfinite(l.shadow_cutoff) ? std::clamp(l.shadow_cutoff, 0.0f, 1.0f) : .5f;
        SDL_PushGPUFragmentUniformData(ctx.commands, 0, &f, sizeof(f));
        SDL_BindGPUFragmentSamplers(pass, 0, &picture, 1);
        SDL_DrawGPUPrimitives(pass, 6, range.count, 0, 0);
        ++ctx.stats.particle_shadow_draws;
        ctx.stats.particle_shadow_instances += range.count;
        if (local) {
            ++ctx.stats.local_shadow_draws;
            ctx.stats.local_shadow_casters += range.count;
            ctx.stats.local_shadow_triangles += u64(range.count) * 2;
        } else {
            ++ctx.stats.shadow_draws;
            ctx.stats.shadow_casters += range.count;
            ctx.stats.cascade_casters[cascade] += range.count;
        }
    }
    return true;
}

void GpuRenderer3D::draw_particles(FrameCtx& ctx, SDL_GPURenderPass* pass, bool reactive, u32 selected_batch, u32 first,
                                   u32 count) {
    const GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    RenderDebugStats3D& stats = ctx.stats;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    if (_particle_batches.empty()) {
        return;
    }
    const bool orthographic = scene.camera.projection == Projection3D::Orthographic;
    const bool encode = !ctx.taa && view->_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    const bool decode = _owner->_color_texture_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    const GpuTexture* soft_depth = ctx.particle_depth                   ? ctx.particle_depth
                                   : ctx.prepass_ran && view->_ao_depth ? &view->_ao_depth
                                                                        : nullptr;
    const bool depth_ready = soft_depth && _soft_particles_available;
    const LinearRgb light_tint = particle_light_tint(scene.lights);
    const Camera3D& camera = scene.camera;
    const Unprojection un = unproject_coefficients(camera.projection_matrix(ctx.aspect));

    const bool any_local =
        (!ctx.chosen.empty() || ctx.lu.counts[0] > 0) &&
        std::any_of(_particle_batches.begin(), _particle_batches.end(), [](const auto& b) { return b.look.lit > 0; });
    const bool maps = ctx.shadows || ctx.moon_cascades > 0 || ctx.local_depth ||
                      (!ctx.surface_only && ctx.lights_variant && _local_map && !_local_views.empty());
    const bool wants_shadows = std::any_of(_particle_batches.begin(), _particle_batches.end(),
                                           [](const auto& b) { return b.look.receives_shadow && b.look.lit > 0; });
    if (wants_shadows && !_capabilities.particle_shadows)
        warn_once(_particle_shadows_warned, "3D: particle shadow reception is unavailable: unshadowed particles");
    const bool shadowed = wants_shadows && maps && _capabilities.particle_shadows;
    ParticleLightUniforms local_lights{};
    local_lights.counts[0] = local_lights.counts[1] = 0;
    if (any_local) {
        local_lights = {};
        const std::size_t points = std::min<std::size_t>(ctx.chosen.size(), max_lights);
        local_lights.counts[0] = static_cast<f32>(points);
        local_lights.counts[1] = ctx.lu.counts[0];
        for (std::size_t i = 0; i < points; ++i) {
            const auto& light = *ctx.chosen[i].second;
            put(local_lights.points + i * 8, light.position, light.radius);
            const f32 size = std::max(light.size, .01f);
            put_color(local_lights.points + i * 8 + 4, light.color, size * size);
        }
        std::copy(std::begin(ctx.lu.spots), std::end(ctx.lu.spots), std::begin(local_lights.spots));
    }
    ParticleDrawUniforms v{};
    std::memcpy(v.view_projection, ctx.drawn[0].m, sizeof(v.view_projection));
    put_clip(v.clip, camera);
    put(v.right, camera.right(), 0.0f);
    put(v.up, camera.up(), 0.0f);
    put(v.eye, camera.position, orthographic ? 1.0f : 0.0f);
    put(v.forward, camera.forward(), 0.0f);
    put(v.sun_direction, normalize(scene.lights.sun.direction), 0.0f);
    put_color(v.sun_light, scene.lights.sun.color, 0.0f);
    if (ctx.fog) {
        fill_fog(v.fog, ctx.fog_look, ctx.fog_sky, orthographic);
        v.fog.view[2] = ctx.fog_sun || ctx.fog_volume_sun ? 1.0f : 0.0f; // the sun's share added after the main pass
        fill_atmosphere(v.sky, ctx.fog_sky, scene.lights.sun.direction);
        if (v.fog.colour[3] > 0.5f)
            _fog_table.update(ctx.fog_sky, scene.lights.sun.direction);
    }
    SDL_PushGPUVertexUniformData(commands, 1, _fog_table.values.data(), sizeof(_fog_table.values));
    const SDL_GPUTextureFormat format = ctx.taa ? hdr_format : view->_format;
    const u32 samples = ctx.taa ? 1u : view->_samples;
    SDL_GPUGraphicsPipeline* bound = nullptr;
    SDL_GPUBuffer* storage = _particle_buffer ? _particle_buffer->handle() : nullptr;
    u32 draws = 0, soft_draws = 0, shadow_draws = 0;
    for (u32 index = 0; index < _particle_batches.size(); ++index) {
        if (selected_batch != ~0u && index != selected_batch)
            continue;
        const ParticleBatch& batch = _particle_batches[index];
        if (batch.composed)
            continue;
        const bool soft = batch.soft && depth_ready;
        const ParticleLook3D& look = batch.look;
        const bool receive = shadowed && look.receives_shadow && look.lit > 0;
        const bool lit_locally = any_local && look.lit > 0 && !receive;
        SDL_GPUGraphicsPipeline* p =
            particle_pipeline(format, samples, batch.look.blend, soft, ctx.main_velocity && !reactive, reactive,
                              lit_locally, receive, bool(batch.gpu));
        if (!p) {
            continue;
        }
        if (p != bound) {
            SDL_BindGPUGraphicsPipeline(pass, p);
            bound = p;
        }
        auto* order = batch.gpu && batch.gpu->order ? batch.gpu->order->buffer().handle()
                      : batch.gpu                   ? batch.gpu->sprites->handle()
                                                    : nullptr;
        const std::array<SDL_GPUBuffer*, 3> buffers{
            batch.gpu ? batch.gpu->sprites->handle() : storage,
            reactive ? (batch.gpu ? batch.gpu_history->samples->buffer().handle() : _particle_previous->handle())
                     : order,
            order};
        SDL_BindGPUVertexStorageBuffers(pass, 0, buffers.data(), (reactive ? 2u : 1u) + u32(bool(batch.gpu)));
        if (reactive) {
            if (batch.gpu) {
                struct Temporal {
                    Mat4f current, prior;
                    f32 right[4], up[4], eye[4], forward[4];
                    u32 history[4];
                } temporal{};
                static_assert(sizeof(Temporal) == 208);
                temporal.current = ctx.view_projections[0];
                temporal.prior = ctx.view->_taa_prior[0];
                const auto& before = batch.gpu_history->camera;
                put(temporal.right, before.right(), 0);
                put(temporal.up, before.up(), 0);
                put(temporal.eye, before.position, before.projection == Projection3D::Orthographic ? 1.f : 0.f);
                put(temporal.forward, before.forward(), 0);
                temporal.history[0] = batch.gpu->desc.max_particles;
                temporal.history[1] = !batch.gpu_history_known;
                temporal.history[2] = look.blend_frames;
                SDL_PushGPUVertexUniformData(commands, 3, &temporal, sizeof(temporal));
            } else {
                const std::array<Mat4f, 2> temporal{ctx.view_projections[0], ctx.view->_taa_prior[0]};
                SDL_PushGPUVertexUniformData(commands, 3, temporal.data(), sizeof(temporal));
            }
        }
        if (receive) {
            push_frame_uniforms(ctx, 0, 1, !reactive);
            push_local_lights(ctx, 0, 2);
        }
        if (lit_locally || reactive) {
            local_lights.counts[2] = lit_locally ? std::clamp(look.lit, 0.0f, 1.0f) : 0;
            SDL_PushGPUVertexUniformData(commands, 2, &local_lights, sizeof(local_lights));
        }
        const Vec3f axis = length_squared(look.axis) > 0.0f ? normalize(look.axis) : Vec3f{0.0f, 1.0f, 0.0f};
        put(v.axis, axis, static_cast<f32>(static_cast<u32>(look.facing)));
        const u32 columns = std::max(look.atlas_columns, 1u), rows = std::max(look.atlas_rows, 1u);
        const u32 frames = look.atlas_frames > 0 ? std::min(look.atlas_frames, columns * rows) : columns * rows;
        put(v.atlas, {static_cast<f32>(columns), static_cast<f32>(rows), static_cast<f32>(frames)},
            look.blend_frames ? 1.0f : 0.0f);
        put(v.stretch, {look.stretch, look.stretch_min, 0.0f}, 0.0f);
        v.first[0] = selected_batch == ~0u ? batch.first : first;
        v.first[1] = ctx.fog && look.fogged ? 1u : 0u;
        v.first[2] = batch.gpu && look.sort;
        SDL_PushGPUVertexUniformData(commands, 0, &v, sizeof(v));
        if (const auto* image = dynamic_cast<const GpuTextureBackend*>(batch.texture.backend().get());
            image && image->texture().belongs_to(_device->handle())) {
            if (image->used_in_frame() != _owner->_frame_serial)
                _owner->retain(batch.texture);
            image->mark_material_read(_owner->_frame_serial);
        }
        const SDL_GPUTextureSamplerBinding picture = texture_binding(batch.texture, Wrap3D::Clamp, Wrap3D::Clamp);
        const bool textured = picture.texture != _owner->_white.handle();
        ParticleFragUniforms f{};
        const LinearRgb tint = mix(LinearRgb{1.0f, 1.0f, 1.0f}, light_tint, std::clamp(look.lit, 0.0f, 1.0f));
        put_color(f.tint, tint, reactive && (receive || lit_locally) ? (ctx.shadow_changed ? 1.f : 0.f) : 1.f);
        put(f.flags,
            {output_flag(encode, ctx.view->_options.compress && !ctx.view->_hdr), decode ? 1.0f : 0.0f,
             static_cast<f32>(static_cast<u32>(look.blend))},
            textured ? 1.0f : 0.0f);
        put(f.disc, {look.softness, look.ring, soft ? look.soft_distance : 0.0f},
            receive ? std::clamp(look.lit, 0.0f, 1.0f) : 0.0f);
        std::memcpy(f.unproject, un.zw, sizeof(f.unproject));
        SDL_PushGPUFragmentUniformData(commands, 0, &f, sizeof(f));
        const std::array<SDL_GPUTextureSamplerBinding, 2> samplers{
            picture,
            SDL_GPUTextureSamplerBinding{soft ? soft_depth->handle() : _owner->_white.handle(), _point_sampler}};
        if (receive) {
            const std::array<SDL_GPUTextureSamplerBinding, 5> shadow_samplers{
                samplers[0], samplers[1],
                SDL_GPUTextureSamplerBinding{ctx.shadows ? ctx.sun_depth->handle() : _no_shadow.handle(),
                                             _compare_sampler},
                SDL_GPUTextureSamplerBinding{ctx.local_depth ? ctx.local_depth->handle()
                                             : !ctx.surface_only && ctx.lights_variant && _local_map &&
                                                     !_local_views.empty()
                                                 ? _local_map.handle()
                                                 : _no_shadow.handle(),
                                             _compare_sampler},
                SDL_GPUTextureSamplerBinding{
                    ctx.moon_cascades > 0 && _moon_map ? _moon_map.handle() : _no_shadow.handle(), _compare_sampler}};
            SDL_BindGPUFragmentSamplers(pass, 0, shadow_samplers.data(), 5);
        } else {
            SDL_BindGPUFragmentSamplers(pass, 0, samplers.data(), soft ? 2u : 1u);
        }
        SDL_DrawGPUPrimitives(pass, 6, selected_batch == ~0u ? batch.count : count, 0, 0);
        ++draws;
        soft_draws += soft ? 1u : 0u;
        shadow_draws += receive ? 1u : 0u;
    }
    if (reactive) {
        stats.taa_reactive_draws += draws;
    } else {
        stats.particle_batches += draws;
        stats.particle_soft += soft_draws;
        stats.particle_shadow_batches += shadow_draws;
        stats.draws += draws;
    }
}

void GpuRenderer3D::resume_2d() {
    _owner->_batch.begin(_owner->current_target(), _owner->_clear_color, /*do_clear=*/false);
}

SDL_GPUTextureSamplerBinding GpuRenderer3D::texture_binding(const Texture& texture, Wrap3D wrap_u, Wrap3D wrap_v,
                                                            std::optional<TextureSampler3D> sampler) {
    const ITextureBackend* backend = texture.backend().get();
    const auto* gpu = backend && backend->kind() == ITextureBackend::Kind::Gpu
                          ? static_cast<const GpuTextureBackend*>(backend)
                          : nullptr;
    return gpu && gpu->texture() && gpu->texture().handle() != _drawn_picture
               ? SDL_GPUTextureSamplerBinding{gpu->texture().handle(), sampler_for(*gpu, wrap_u, wrap_v, sampler)}
               : SDL_GPUTextureSamplerBinding{_owner->_white.handle(), _owner->_sampler_linear};
}

// What a pass with cut-outs binds for one: the base colour's alpha, and the cutoff.
void GpuRenderer3D::bind_cutout(SDL_GPUCommandBuffer* commands, SDL_GPURenderPass* pass, const Material3D& material) {
    if (cutout_surface(material)) {
        // A surface's cut-out: all five maps, and its parameters, the sRGB decoding and the time after the cutoff.
        const std::array<SDL_GPUTextureSamplerBinding, 5> maps{
            texture_binding(material.texture, material.wrap_u, material.wrap_v, material.texture_samplers[0]),
            texture_binding(material.metallic_roughness, material.wrap_u, material.wrap_v,
                            material.texture_samplers[1]),
            texture_binding(material.normal, material.wrap_u, material.wrap_v, material.texture_samplers[2]),
            texture_binding(material.occlusion, material.wrap_u, material.wrap_v, material.texture_samplers[3]),
            texture_binding(material.emissive_texture, material.wrap_u, material.wrap_v, material.texture_samplers[4])};
        SDL_BindGPUFragmentSamplers(pass, 0, maps.data(), u32(maps.size()));
        struct {
            f32 cutoff[4], uv[4], surface[surface_param_count3d];
        } u{{material.alpha_cutoff, _owner->_color_texture_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM ? 1.0f : 0.0f,
             _cutout_time, 0.0f},
            {material.uv_scale.x, material.uv_scale.y, material.uv_offset.x, material.uv_offset.y},
            {}};
        std::memcpy(u.surface, material.shader_params.data(), sizeof(u.surface));
        SDL_PushGPUFragmentUniformData(commands, 0, &u, sizeof(u));
        return;
    }
    const SDL_GPUTextureSamplerBinding base =
        texture_binding(material.texture, material.wrap_u, material.wrap_v, material.texture_samplers[0]);
    SDL_BindGPUFragmentSamplers(pass, 0, &base, 1);
    const CutoffUniforms u{{material.alpha_cutoff, 0.0f, 0.0f, 0.0f},
                           {material.uv_scale.x, material.uv_scale.y, material.uv_offset.x, material.uv_offset.y}};
    SDL_PushGPUFragmentUniformData(commands, 0, &u, sizeof(u));
}

GpuRenderer3D::Pass GpuRenderer3D::pass_of(const Material3D& m) {
    return m.wireframe                                              ? Pass::Wire
           : m.blend == Blend3D::Opaque || m.blend == Blend3D::Mask ? Pass::Opaque
           : m.blend == Blend3D::Alpha                              ? Pass::Alpha
                                                                    : Pass::Additive;
}

namespace {

// Whether a scene has a particle batch that asks for soft particles (its own, or an active weather layer's).
bool scene_has_soft_particles(const Scene3D& scene) {
    for (const auto& system : scene.gpu_particle_draws())
        if (system.backend()->description().look.soft && system.backend()->description().look.soft_distance > 0)
            return true;
    for (const Scene3D::ParticleDraw& d : scene.particle_draws()) {
        if (d.look.soft && d.look.soft_distance > 0.0f) {
            return true;
        }
    }
    const Weather3D& w = scene.weather;
    for (const WeatherLayer3D* layer : {&w.rain, &w.snow, &w.dust, &w.mist}) {
        if (layer->intensity > 0.0f && layer->look.soft && layer->look.soft_distance > 0.0f) {
            return true;
        }
    }
    return false;
}

} // namespace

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

    // Temporal anti-aliasing (Scene3D::taa): every pass that draws the picture
    // uses a projection moved by this frame's sub-pixel jitter (`drawn`), while
    // what decides what is seen (the frustums, the cascades' fit) and what is
    // asked of the picture (the pick pass, Camera3D::project and ray) stay
    // exact. It replaces MSAA, and the sums that need the main pass's own
    // depth (the occlusion's, the contact shadows') are given the jittered
    // projection, so that they unproject what the pre-pass drew.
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
    if (ctx.taa && !_taa_available) {
        warn_once(_taa_warned, "3D: temporal anti-aliasing asked for, but this device cannot do it: off");
        ctx.taa = ctx.temporal = false;
    }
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
    if (ctx.taa &&
        !(ensure_taa_targets(*view, taa_settings.sharpness > 0.0f) &&
          (needs_prepass ? ensure_ao_targets(*view, scene.ambient_occlusion.half_resolution,
                                             scene.ambient_occlusion.enabled, ctx.contact_wanted, /*velocity=*/true)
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
                     (ctx.taa ? _taa_depth_sampled : _ao_available);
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

void GpuRenderer3D::fog_under_clouds(FrameCtx& ctx) {
    const Scene3D& scene = ctx.scene;
    ctx.fog_sky = scene.sky;
    ctx.fog_look = scene.fog;
    if (!ctx.fog || ctx.surface_only || !_clouds_trace_pipeline || !clouds_possible(scene.clouds, scene.camera)) {
        return;
    }
    // Under clouds covering a share f of the sky round the camera, the air is lit less by the sun and more by the
    // clouds' own light: the sky's colour is (1 - f) of the clear sky's and f of the light the clouds' bases show (half
    // the sky's from above and half the ground's: their ambient terms, in grey), and the sun's glow (1 - f) of its.
    // The fog's passes that walk the sun through the clouds' shadow (fog_volume, fog_sun) keep the scene's.
    // (A map of the game's: its texels are on the GPU only, so its share is taken as the coverage asked for.)
    const f32 f = scene.clouds.weather_map ? std::clamp(scene.clouds.coverage, 0.0f, 1.0f)
                                           : cloud_model::cover_share(scene.clouds, scene.camera.position, scene.time);
    if (f <= 0.0f) {
        return;
    }
    make_cloud_params(ctx);
    const CloudParamUniforms& k = ctx.cloud_params;
    // (Neutral: the clouds' droplets scatter the sky's and the sun's light many times without changing its hue, and
    // under them it is mostly the sun's: their light's luminance in grey.)
    const f32 a = 0.5f * k.detail_offset[3];
    const f32 grey =
        (0.2126f * (k.ambient_top[0] + k.ambient_bottom[0]) + 0.7152f * (k.ambient_top[1] + k.ambient_bottom[1]) +
         0.0722f * (k.ambient_top[2] + k.ambient_bottom[2])) *
        a;
    const LinearRgb base{grey, grey, grey};
    ctx.fog_sky.intensity *= 1.0f - f;
    ctx.fog_sky.night_color = ctx.fog_sky.night_color + base * f;
    ctx.fog_look.sun_scatter *= 1.0f - f;
}

void GpuRenderer3D::fit_sun_shadow(FrameCtx& ctx) {
    const Scene3D& scene = ctx.scene;
    // The sun's shadow: an orthographic view along its light over the area.
    const Lights3D& lights = scene.lights;
    const Bounds3D& area = lights.shadow_area;
    const Vec3f area_size = area.size();
    ctx.cascades = 0;
    ctx.shadows =
        ctx.sun_shines && lights.sun_shadow_strength > 0.0f && area_size.x > 0 && area_size.y >= 0 && area_size.z > 0 &&
        length_squared(lights.sun.direction) > 0 &&
        (ctx.cascades =
             (ctx.public_shadow ? std::clamp(lights.shadow_cascades, 1u, std::min(ctx.sun_layers, max_shadow_cascades))
                                : ensure_shadow_map(lights.shadow_resolution, lights.shadow_cascades,
                                                    ctx.portal_sun.shadow_count))) > 0;
    if (!ctx.public_shadow) {
        ctx.sun_depth = &_shadow_map;
        ctx.sun_size = _shadow_size;
        ctx.sun_layers = _shadow_layers;
    }
    if (ctx.shadows && !ctx.public_shadow) {
        u32 at = ctx.cascades;
        for (u32 i = 0; i < ctx.portal_sun.count; ++i) {
            auto& layer = ctx.portal_sun.lights[i].aperture[3];
            if (layer < -1.5f)
                continue;
            layer = at < ctx.sun_layers ? f32(at++) : -2.0f;
        }
    }
    if (ctx.shadows && ctx.cascades > 1) {
        ctx.plan = fit_shadow_cascades(scene.camera, ctx.aspect, normalize(lights.sun.direction), area, ctx.cascades,
                                       lights.shadow_distance, ctx.sun_size);
        ctx.cascades = ctx.plan.count;
        for (u32 k = 0; k < ctx.cascades; ++k) {
            ctx.cascade_frustums[k] = frustum_of(ctx.plan.cascade[k].view_projection);
            const ShadowCascade3D& c = ctx.plan.cascade[k];
            ctx.slice_frustums[k] =
                frustum_of(slice_of(scene.camera, c.slice_near, c.slice_far).view_projection(ctx.aspect));
        }
    } else if (ctx.shadows) {
        ctx.sun_shared = !ctx.public_shadow && lights.cache_shadows && !scene.lod.enabled;
        const SunBox3D box = fit_sun_box(area, normalize(lights.sun.direction));
        ctx.light_vp =
            Mat4f::orthographic(box.lo.x, box.hi.x, box.lo.y, box.hi.y, box.z_near, box.z_far) * box.light_view;
        ctx.light_frustum = frustum_of(ctx.light_vp);
        ctx.texel_world = std::max(box.hi.x - box.lo.x, box.hi.y - box.lo.y) / static_cast<f32>(ctx.sun_size);
        ctx.depth_range = std::max(box.z_far - box.z_near, 0.01f);
    }
}

bool GpuRenderer3D::ensure_local_map(u32 side, u32 layers) {
    if (_shadow_format == SDL_GPU_TEXTUREFORMAT_INVALID || layers == 0) {
        return false;
    }
    side = std::clamp(side, 64u, 4096u);
    layers = std::min(layers, max_local_shadow_layers);
    // Only ever more layers at one side (a light going out of view does not shrink the array, and coming back does
    // not make it again), as the array is part of what the cache keeps.
    if (_local_map && _local_side == side) {
        if (layers <= _local_layers) {
            return true;
        }
    }
    try {
        _local_map =
            _device->create_target_array(side, side, layers, _shadow_format,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        _local_side = side;
        _local_layers = layers;
        ++_local_generation; // a new array: nothing cached is in it
        return true;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: no shadow map for local lights",
                       (LogFields{{.name = "side", .value = std::to_string(side)},
                                  {.name = "layers", .value = std::to_string(layers)},
                                  {.name = "reason", .value = e.what()}}));
    }
    _local_map = {};
    _local_side = 0;
    _local_layers = 0;
    ++_local_generation;
    return false;
}

u32 GpuRenderer3D::ensure_moon_map(u32 side, u32 layers) {
    if (_shadow_format == SDL_GPU_TEXTUREFORMAT_INVALID || layers == 0) {
        return 0;
    }
    side = std::clamp(side, 64u, 8192u);
    layers = std::clamp(layers, 1u, max_shadow_cascades);
    if (_moon_map && _moon_side == side && _moon_layers >= layers) {
        return _moon_layers;
    }
    const u32 want = _moon_map && _moon_side == side ? std::max(layers, _moon_layers) : layers;
    try {
        _moon_map = _device->create_target_array(
            side, side, want, _shadow_format, SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        _moon_side = side;
        _moon_layers = want;
        ++_moon_generation;
        return want;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F(
            "render", "3D: no shadow map for the fill light",
            (LogFields{{.name = "side", .value = std::to_string(side)}, {.name = "reason", .value = e.what()}}));
    }
    _moon_map = {};
    _moon_side = 0;
    _moon_layers = 0;
    ++_moon_generation;
    return 0;
}

bool GpuRenderer3D::ensure_gi_sun_map() {
    if (_shadow_format == SDL_GPU_TEXTUREFORMAT_INVALID) {
        return false;
    }
    if (_gi_sun_map) {
        return true;
    }
    try {
        _gi_sun_map =
            _device->create_target_array(gi_sun_map_side, gi_sun_map_side, 1, _shadow_format,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        _gi_sun_side = gi_sun_map_side;
        ++_gi_sun_generation;
        return true;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: no sun map for global illumination: its voxels' sunlight marched instead",
                       (LogFields{{.name = "reason", .value = e.what()}}));
    }
    _gi_sun_map = {};
    _gi_sun_side = 0;
    ++_gi_sun_generation;
    return false;
}

namespace {

// A shadow-casting light's map side: its own, or the default; at most what the array is made for.
u32 local_resolution(const auto& light, const Lights3D& lights) {
    return std::clamp(light.shadow_resolution != 0 ? light.shadow_resolution : lights.local_shadow_resolution, 64u,
                      4096u);
}

// A map's side in the array: its light's resolution rounded up to a power of two, at most the array's `side`.
u32 local_map_size(u32 resolution, u32 side) {
    return std::min(std::bit_ceil(std::max(resolution, 1u)), side);
}

// Where a local map is in the array: its layer and its square's corner (texels) and side.
struct LocalPlace {
    u32 layer = 0, x = 0, y = 0, size = 0;
};

// Places `maps` (each its index in `places` and its power-of-two side, at most `side`) in an array of `side` x `side`
// layers: the largest first (then by index, so that the same maps land in the same places from frame to frame), each
// layer filled in Z order by squares of the map's side at multiples of it, so none overlap and a layer is full before
// the next is begun. Returns the layers used.
u32 pack_local_maps(u32 side, std::span<const std::pair<u32, u32>> maps, std::span<LocalPlace> places) {
    if (maps.empty()) {
        return 0;
    }
    std::vector<std::pair<u32, u32>> order(maps.begin(), maps.end());
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    const auto spread = [](u64 v) { // every other bit of a Morton code
        v &= 0x5555555555555555ull;
        v = (v | (v >> 1)) & 0x3333333333333333ull;
        v = (v | (v >> 2)) & 0x0f0f0f0f0f0f0f0full;
        v = (v | (v >> 4)) & 0x00ff00ff00ff00ffull;
        v = (v | (v >> 8)) & 0x0000ffff0000ffffull;
        v = (v | (v >> 16)) & 0x00000000ffffffffull;
        return static_cast<u32>(v);
    };
    u32 layer = 0, unit = side;
    u64 cursor = 0; // squares of `unit` used in `layer`, in Z order
    for (const auto& [index, size] : order) {
        while (unit > size && unit > 1) {
            unit /= 2;
            cursor *= 4;
        }
        const u64 per_layer = static_cast<u64>(side / unit) * (side / unit);
        if (cursor >= per_layer) {
            ++layer;
            cursor = 0;
        }
        if (index < places.size()) {
            places[index] = {layer, spread(cursor) * unit, spread(cursor >> 1) * unit, size};
        }
        ++cursor;
    }
    return layer + 1;
}

// What a cut-out's shadow is a function of besides its mesh, its copies and its base map: the alpha it is cut by.
void cutout_key(CacheBytes& payload, const Material3D& material) {
    payload.value(material.alpha_cutoff);
    payload.value(material.color.a);
    payload.value(material.uv_scale);
    payload.value(material.uv_offset);
    payload.value(material.wrap_u);
    payload.value(material.wrap_v);
}

// The inputs of a surface that moves a caster's vertices or cuts it out: its parameters, the time, its maps and what is
// in them. False: one is drawn into without a trace (a render target), so nothing can be kept.
bool surface_key(CacheBytes& payload, const Material3D& material, const void* surface, f32 time, Vec3f eye,
                 Vec3f forward, std::span<const ITextureBackend* const> maps) {
    payload.value(reinterpret_cast<std::uintptr_t>(surface));
    payload.value(time);
    payload.value(eye); // (where a vertex offset reads it: a terrain's levels)
    payload.value(forward);
    payload.value(material.uv_scale);
    payload.value(material.uv_offset);
    payload.append(material.shader_params.data(), sizeof(material.shader_params));
    for (const ITextureBackend* t : maps) {
        const auto* map = dynamic_cast<const GpuTextureBackend*>(t);
        if (map && map->premultiplied())
            return false;
        payload.value(reinterpret_cast<std::uintptr_t>(t));
        payload.value(map ? map->version() : u64{0});
    }
    return true;
}

// Whether the view could see anything of a pyramid from `apex` out along `axis` (the face of a cube map: `tan_half` the
// tangent of its half angle, `far` its depth): the corners all behind one of the view's planes say no; conservative.
bool pyramid_in(const GpuFrustum& view, Vec3f apex, Vec3f axis, Vec3f up, f32 tan_half, f32 far) {
    const Vec3f right = normalize(cross(axis, up));
    const Vec3f u = cross(right, axis);
    const Vec3f centre = apex + axis * far;
    const f32 h = tan_half * far;
    const std::array<Vec3f, 5> corners{apex, centre + right * h + u * h, centre - right * h + u * h,
                                       centre + right * h - u * h, centre - right * h - u * h};
    for (u32 k = 0; k < view.count; ++k) {
        const Vec4f& p = view.planes[k];
        bool any_in = false;
        for (const Vec3f& c : corners) {
            if (p.x * c.x + p.y * c.y + p.z * c.z + p.w >= 0.0f) {
                any_in = true;
                break;
            }
        }
        if (!any_in) {
            return false;
        }
    }
    return true;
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
        ctx.lights_variant = _lights_available && (!ctx.spots.empty() || ctx.chosen.size() > max_lights ||
                                                   (lights.sun_shadow_strength > 0 && lights.sun_shadow_strength < 1));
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
    const bool needs_variant = !ctx.spots.empty() || asked || moon_asked ||
                               (lights.sun_shadow_strength < 1.0f && lights.sun_shadow_strength > 0.0f);
    if (needs_variant && !_lights_available) {
        warn_once(_lights_warned, "3D: spot lights, local shadows or the fill light's shadow asked for, but this "
                                  "device's shaders for them were not made: off");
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
        if (_spot_slots.held[slot] != 0)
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
    const auto add_view = [&](const LocalShadowView3D& v, u32 map, u32 res, u32 kind, u32 owner, Vec3f centre,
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
        _local_views.push_back(std::move(view));
        return static_cast<u32>(_local_views.size() - 1);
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
        add_view(v, layer, res, 0, ctx.spots[k], c, r, l.position, kin::spot_cone(l).axis);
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
            const u32 view = add_view(v, base + f, res, 1, index, l.position, l.radius, l.position, axes[f]);
            const Vec3f up = std::abs(axes[f].y) > 0.99f ? Vec3f{0.0f, 0.0f, -1.0f} : Vec3f{0.0f, 1.0f, 0.0f};
            // A face no visible surface can fall in is not drawn.
            _local_views[view].wanted =
                !ctx.scene.cull || pyramid_in(ctx.frustums[0], l.position, axes[f], up, v.tan_half, v.far_plane);
        }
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
    if (maps_possible && scene.debug.gi_sun_map && gi.enabled && gi.probes.enabled && _gi_available && ctx.sun_shines &&
        lights.sun_shadow_strength > 0.0f && length_squared(lights.sun.direction) > 0.0f && gi_area.size().x > 0 &&
        gi_area.size().y > 0 && gi_area.size().z > 0 && ensure_gi_sun_map()) {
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
    ctx.lights_variant =
        _lights_available &&
        (!ctx.spots.empty() || any_spot_map || any_point_map || ctx.moon_cascades > 0 ||
         (lights.sun_shadow_strength < 1.0f && lights.sun_shadow_strength > 0.0f) || ctx.chosen.size() > max_lights);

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

// The local views' casters: each view's copies by sphere against its frustum (a spot's cone and its radius, a cube's
// face, a moon cascade as the sun's are tested), the exact bytes each draw is a function of when the cache is on (a
// view whose bytes are those of the render before is not drawn again), and what the others draw: the union of their
// copies as instances, a list of them for each (view, draw, level), and the posed ones' joint offsets.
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
        list.reserve(ctx.chosen.size() + ctx.spots.size());
        spheres.reserve(list.capacity());
        for (std::size_t j = 0; j < ctx.chosen.size(); ++j) {
            const PointLightSource3D& l = *ctx.chosen[j].second;
            GridLight g{};
            put(g.at, l.position, l.radius);
            const f32 size = std::max(l.size, 0.01f);
            put_color(g.colour, l.color, size * size);
            put(g.axis, {}, -2.0f);
            put(g.cone, {0.0f, ctx.point_layers[j], 0.0f}, 0.0f);
            list.push_back(g);
            spheres.push_back({l.position, l.radius});
        }
        for (std::size_t k = 0; k < ctx.spots.size(); ++k) {
            const SpotLightSource3D& l = lights.spots[ctx.spots[k]];
            const SpotCone3D cone = spot_cone(l);
            GridLight g{};
            put(g.at, l.position, l.radius);
            const f32 size = std::max(l.size, 0.01f);
            put_color(g.colour, l.color, size * size);
            put(g.axis, cone.axis, cone.cos_outer);
            put(g.cone, {cone.scale, ctx.spot_layers[k], 0.0f}, 0.0f);
            list.push_back(g);
            Vec3f c;
            f32 r;
            spot_bounding_sphere(l, c, r);
            spheres.push_back({c, r});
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

void GpuRenderer3D::clear_local_gather(LocalGatherCache& cache) {
    _local_gather_bytes -= cache.bytes();
    std::vector<LocalGatherCache::Row>().swap(cache.rows);
    std::vector<u32>().swap(cache.copies);
    std::vector<u64>().swap(cache.sort_keys);
    std::vector<u8>().swap(cache.sort_order);
    std::vector<u16>().swap(cache.sort_counts);
    cache.program = {};
    cache.valid = false;
}

void GpuRenderer3D::trim_local_gather(u64 budget) {
    for (auto& cache : _local_gather_cache) {
        if (!cache.observed)
            continue;
        const auto life = cache.lifetime.lock();
        if (!life || *life != cache.key.scene) {
            clear_local_gather(cache);
            cache = {};
        }
    }
    while (_local_gather_bytes > budget) {
        LocalGatherCache* oldest = nullptr;
        for (auto& cache : _local_gather_cache)
            if (cache.bytes() && (!oldest || cache.frame < oldest->frame))
                oldest = &cache;
        if (!oldest)
            break;
        clear_local_gather(*oldest);
    }
}

bool GpuRenderer3D::same_local_gather_key(const LocalGatherKey& a, const LocalGatherKey& b) {
    return a.scene == b.scene && a.revision == b.revision && a.refs == b.refs && a.kind == b.kind &&
           a.culled == b.culled && a.bounded == b.bounded && a.radius == b.radius && a.centre.x == b.centre.x &&
           a.centre.y == b.centre.y && a.centre.z == b.centre.z &&
           std::memcmp(a.projection.m, b.projection.m, sizeof(a.projection.m)) == 0 &&
           a.frustum.count == b.frustum.count &&
           std::memcmp(a.frustum.planes.data(), b.frustum.planes.data(), a.frustum.count * sizeof(Vec4f)) == 0;
}

GpuRenderer3D::LocalGatherCache* GpuRenderer3D::local_gather_plan(const FrameCtx& ctx, const LocalView& view, u32 refs,
                                                                  bool& ready) {
    ready = false;
    if (ctx.public_local || view.moon || view.gi_sun || view.portal_sun || !view.wanted)
        return nullptr;
    const auto& source = ctx.scene;
    const LocalGatherKey key{source.draw_identity(),
                             source.draw_layout_revision(),
                             refs,
                             view.kind,
                             view.view_projection,
                             view.frustum,
                             view.centre,
                             view.radius,
                             view.bounded,
                             source.cull};
    LocalGatherCache* cell = nullptr;
    const u64 frame = _owner->_frame_serial;
    for (auto& cache : _local_gather_cache) {
        if (cache.observed && cache.key.scene == key.scene && cache.slot == view.cache) {
            cell = &cache;
            break;
        }
        // Keep active scenes/slots independent. A full set falls back to fresh
        // gathering instead of evicting another view of this/last GPU frame.
        if (!cache.observed || (cache.frame + 1 < frame && (!cell || cache.frame < cell->frame)))
            cell = &cache;
    }
    if (!cell)
        return nullptr;
    ready = cell->observed && cell->slot == view.cache && same_local_gather_key(cell->key, key);
    if (!ready) {
        clear_local_gather(*cell);
        cell->key = key;
        cell->lifetime = source.draw_lifetime();
        cell->slot = view.cache;
        cell->observed = true;
    }
    cell->frame = frame;
    return cell;
}

bool GpuRenderer3D::static_shadow_ref(const DrawRef& ref, const Scene3D& scene) const {
    const Material3D& material = ref.draw->material;
    return ref.scene == 0 && !scene.instances_exposed() && !ref.batch && !ref.skinned && !ref.mesh->dynamic &&
           !ref.mesh->clusters && ref.mesh->levels.size() == 1 && material.blend == Blend3D::Opaque &&
           !ref.draw->material_live() && !material.wireframe && !(material.surface.backend() && pass_surface(material));
}

void GpuRenderer3D::overwrite_local(LocalCache::Array array, u32 layer, u32 x, u32 y, u32 size,
                                    const LocalCache* drawn) {
    for (LocalCache& cache : _local_cache) {
        if (!cache.valid || cache.array != array || cache.layer != layer || cache.x >= x + size ||
            x >= cache.x + cache.size || cache.y >= y + size || y >= cache.y + cache.size)
            continue;
        // (A portal's two phases draw into one map: neither takes the other's place.)
        const auto at = static_cast<std::size_t>(&cache - _local_cache.data());
        const auto by = drawn ? static_cast<std::size_t>(drawn - _local_cache.data()) : _local_cache.size();
        const std::size_t first = gi_sun_cache + 1;
        if (at == by || (array == LocalCache::Array::Sun && by < _local_cache.size() && at >= first && by >= first &&
                         (at - first) / 2 == (by - first) / 2))
            continue;
        cache.valid = false;
    }
}

void GpuRenderer3D::clear_local_static() {
    _local_static_map = {};
    _local_static_generation = _local_static_attempt = 0;
    _local_static_idle = 0;
    for (auto& cache : _local_static_cache)
        cache = {};
}

bool GpuRenderer3D::ensure_local_static_map() {
    constexpr u64 budget = 64ull * 1024 * 1024;
    const u64 bytes = u64(_local_side) * _local_side * _local_layers * 4;
    if (!_local_map || !bytes || bytes > budget || _shadow_format != SDL_GPU_TEXTUREFORMAT_D32_FLOAT ||
        !_shadow_restore_shader)
        return false;
    if (_local_static_map && _local_static_generation == _local_generation)
        return true;
    if (_local_static_attempt == _local_generation)
        return false; // Retry an allocation failure only after the atlas changes or caching is reset.
    _local_static_attempt = _local_generation;
    try {
        _local_static_map =
            _device->create_target_array(_local_side, _local_side, _local_layers, _shadow_format,
                                         SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER);
        _local_static_generation = _local_generation;
        for (auto& cache : _local_static_cache)
            cache.valid = false;
        return bool(_local_static_map);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: static shadow atlas unavailable; drawing full maps",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        return false;
    }
}

void GpuRenderer3D::build_local_shadows(FrameCtx& ctx) {
    RenderDebugStats3D& stats = ctx.stats;
    const Lights3D& lights = ctx.scene.lights;
    if (!ctx.public_local &&
        (!lights.cache_shadows || !_local_map || (_local_static_map && _local_static_generation != _local_generation)))
        clear_local_static();
    const bool static_refs = !ctx.public_local && lights.cache_shadows && _shadow_restore_shader;
    if (!static_refs) {
        _local_static_refs.clear();
        _local_static_refs_valid = false;
    }
    const u64 gather_budget = ctx.scene.debug.cache_local_shadow_gather
                                  ? std::min<u32>(ctx.scene.debug.local_shadow_gather_budget, 4 * 1024 * 1024)
                                  : 0;
    trim_local_gather(gather_budget);
    stats.local_gather_cache_bytes = _local_gather_bytes;
    if (_local_views.empty()) {
        return;
    }
    // Each copy's flat place, shared with _visible and the bounds computed by cull_and_upload.
    std::vector<u32> base(_refs.size() + 1, 0);
    std::vector<u8> caster(_refs.size(), 0);
    constexpr u32 local_chunk = 2048;
    JobSystem* jobs = _owner->_jobs;
    bool any_skinned = false, direct = false;
    u32 main_refs = 0;
    for (u32 p = 0; p < _pieces.size();) {
        const Piece& span = _pieces[p];
        const u32 r = span.ref;
        const DrawRef& ref = _refs[r];
        if (span.resident_end && ref.direct) {
            // Complete one-copy refs share the source and caster eligibility.
            // Derive their flat places and membership without a strided ref walk.
            const u32 n = span.resident_end - p;
            std::iota(base.begin() + r + 1, base.begin() + r + n + 1, base[r] + 1);
            std::fill_n(caster.begin() + r, n, u8(ref.scene == 0 && casts_into_local(ref.draw->material)));
            main_refs += ref.scene == 0 ? n : 0u;
            direct = direct || ref.scene == 0;
            p = span.resident_end;
            continue;
        }
        base[r + 1] = base[r] + ref.draw->count;
        main_refs += ref.scene == 0;
        direct = direct || (ref.scene == 0 && ref.direct);
        if (ref.scene == 0 && casts_into_local(ref.draw->material) &&
            (!ref.skinned || (_skinning_available && ref.mesh->skin))) {
            caster[r] = 1;
            any_skinned = any_skinned || ref.skinned;
        }
        do {
            ++p;
        } while (p < _pieces.size() && _pieces[p].ref == r);
    }
    if (static_refs &&
        (!_local_static_refs_valid || _local_static_refs.size() != _refs.size() || ctx.scene.instances_exposed())) {
        _local_static_refs.assign(_refs.size(), 0);
        if (!ctx.scene.instances_exposed())
            for (u32 r = 0; r < _refs.size(); ++r)
                _local_static_refs[r] = caster[r] && static_shadow_ref(_refs[r], ctx.scene);
        _local_static_refs_valid = !ctx.scene.instances_exposed();
    }
    constexpr u32 view_limit = max_local_shadow_layers + max_shadow_cascades + 1;
    std::array<LocalGatherCache*, view_limit> plans{};
    std::array<u8, view_limit> ready{}, hits{};
    u32 fresh_views = 0, cached_views = 0;
    for (u32 v = 0; v < _local_views.size(); ++v) {
        if (!_local_views[v].wanted)
            continue;
        if (gather_budget && direct) {
            bool stable = false;
            plans[v] = local_gather_plan(ctx, _local_views[v], main_refs, stable);
            ready[v] = stable;
            if (plans[v]) {
                hits[v] = plans[v]->valid;
                if (hits[v]) {
                    ++stats.local_gather_cache_hits;
                    stats.local_gather_cached_tests += plans[v]->tests;
                    stats.local_gather_cached_copies += plans[v]->copies.size();
                } else {
                    ++stats.local_gather_cache_misses;
                }
            }
        }
        hits[v] ? ++cached_views : ++fresh_views;
    }
    // Preserve draw/copy order for packing, but schedule ranges containing many copies,
    // not one job for each tiny draw (terrain commonly has thousands of one-copy draws).
    struct Piece2 {
        u32 ref, begin, end, group;
    };
    std::vector<Piece2> sphere_pieces, dynamic_pieces;
    for (u32 index = 0; index < _pieces.size();) {
        const Piece& p = _pieces[index];
        // With every wanted view cached, static direct copies come from the
        // selection programs. Only the live pieces need a new work list.
        if (!fresh_views && p.resident_end && _refs[p.ref].direct) {
            index = p.resident_end;
            continue;
        }
        ++index;
        if (!caster[p.ref])
            continue;
        const auto append = [&](std::vector<Piece2>& pieces) {
            if (!pieces.empty()) {
                Piece2& last = pieces.back();
                if (last.ref == p.ref && last.group == p.group && last.end == p.begin &&
                    p.end - last.begin <= local_chunk) {
                    last.end = p.end;
                    return;
                }
            }
            pieces.push_back({p.ref, p.begin, p.end, p.group});
        };
        if (fresh_views)
            append(sphere_pieces);
        if (cached_views && !_refs[p.ref].direct)
            append(dynamic_pieces);
    }
    const bool cache_on = lights.cache_shadows;
    std::array<u8, view_limit> deferred{}, compact{};
    for (u32 v = 0; v < _local_views.size(); ++v) {
        // Immutable opaque selections are already validated by the gather key.
        // Keep them in the source-relative program, rather than expanding them
        // merely to serialize the same transforms for every map every frame.
        compact[v] = hits[v] && plans[v]->rigid && cache_on && !ctx.shadow_history && !ctx.public_local;
        deferred[v] =
            hits[v] && (!cache_on || compact[v]) && !ctx.shadow_history && !ctx.public_local && !_local_views[v].gi_sun;
    }
    const GpuFrustum& camera = ctx.frustums[0];
    const bool culled = ctx.scene.cull;
    const Bounds3D& area = lights.shadow_area;
    std::array<shadow_reach::Ray, max_shadow_cascades> moon_rays;
    if (culled)
        for (const LocalView& view : _local_views)
            if (view.moon && view.wanted)
                moon_rays[view.layer] = shadow_reach::Ray{area, view.down};
    _local_entries.clear();
    // The copies of each view, by (draw, level): per view, per caster draw, the copies passing the tests bucketed by
    // level. A clustered mesh's copies have each their cut, as the light's map sees them: a run of compacted indices,
    // and the clusters' numbers (what the cache keys on).
    struct Found {
        u32 ref, level;
        std::span<u32> copies;
        bool clustered = false; // its copies are cut for the light's map (below)
        u32 run_first = 0;      // one final _local_runs entry per kept clustered copy
    };
    static_assert(sizeof(Found) <= 32);
    struct ViewCull {
        const GpuFrustum* frustum;
        bool reaches(Vec3f c, f32 r) const { return sphere_in(*frustum, c, r); }
        u32 views(Vec3f c, f32 r) const { return sphere_in(*frustum, c, r) ? 1u : 0u; }
    };
    _local_cluster_indices.clear();
    _local_runs.clear();
    std::vector<SelectedCluster3D> picks;
    std::vector<u8> seen;
    std::vector<u32> stack;
    std::vector<std::vector<Found>> found(_local_views.size());
    std::array<u64, view_limit> static_tests{};
    // What each view can see of each caster draw, in tasks of a piece of a draw: all of them in one call to the workers
    // when there are many copies. One classification byte per candidate copy instead of an allocating vector per
    // task/level. Workers own disjoint byte ranges and counts. A flat copy list is packed after they finish; Found only
    // holds spans into it, so even many one-copy draws need no per-draw allocation.
    constexpr u8 cut_bucket = max_mesh_levels, rejected = 255;
    // Selection storage is independent of the final GPU list. Fingerprints and
    // cluster cuts finish before source-order slot assignment and window emission.
    std::vector<u32>& found_copies = _local_selection_list;
    const auto find_live_copies = [&]() {
        // Cached static selections need only current live rows. Complex view
        // reach/LOD/cluster classifications retain the general gather below.
        if (fresh_views || cached_views < 2 || dynamic_pieces.empty())
            return false;
        for (const auto& view : _local_views)
            if (view.wanted && view.moon)
                return false;
        u64 copies = 0;
        for (const auto& piece : dynamic_pieces) {
            if (_refs[piece.ref].levels != 1 || _refs[piece.ref].clustered)
                return false;
            copies += piece.end - piece.begin;
        }
        u64 max_selected = copies * cached_views;
        for (u32 v = 0; v < _local_views.size(); ++v)
            if (hits[v] && !deferred[v])
                max_selected += plans[v]->copies.size();
        if (max_selected > std::numeric_limits<u32>::max())
            return false;
        static_assert(view_limit <= 64);
        std::array<u32, view_limit> view_indices{};
        u32 views = 0;
        for (u32 v = 0; v < _local_views.size(); ++v)
            if (_local_views[v].wanted)
                view_indices[views++] = v;
        std::array<std::optional<sphere_cull4::Test>, view_limit> tests;
        std::array<u8, view_limit> full_operations{};
        for (u32 v = 0; v < views; ++v) {
            const auto& view = _local_views[view_indices[v]];
            tests[v].emplace(std::span<const Vec4f>{view.frustum.planes.data(), view.frustum.count}, view.centre,
                             view.radius, view.bounded);
            full_operations[v] = static_cast<u8>(((1u << view.frustum.count) - 1) | (view.bounded ? 0x80u : 0u));
        }
        struct LiveRange {
            const Vec4f* spheres;
            u64 accepted, tested;
            std::size_t first;
            u32 ref, begin, count;
        };
        std::vector<LiveRange> ranges;
        std::vector<u8> operations;
        std::vector<u32> counts, batches{0};
        ranges.reserve(dynamic_pieces.size());
        operations.reserve(dynamic_pieces.size() * views);
        counts.reserve(dynamic_pieces.size() * views);
        std::size_t mask_count = 0, candidates = 0, classified = 0;
        u32 in_batch = 0;
        for (const auto& piece : dynamic_pieces) {
            const auto& ref = _refs[piece.ref];
            const CullGroup* group =
                !ctx.portal_shadow_pass && piece.group != ~0u ? &_cull_groups[piece.group] : nullptr;
            const u32 n = piece.end - piece.begin;
            u64 accepted = 0, tested = 0;
            std::array<u8, view_limit> current{};
            for (u32 v = 0; v < views; ++v) {
                const auto& view = _local_views[view_indices[v]];
                const u64 bit = u64{1} << v, group_bit = u64{1} << view_indices[v];
                if (group && !(group->local_mask & group_bit)) {
                    stats.local_group_rejected += n;
                    continue;
                }
                const u8 planes =
                    group ? group->local_planes[view_indices[v]] : static_cast<u8>((1u << view.frustum.count) - 1);
                const bool inside = group && (group->local_radius_inside & group_bit);
                const bool all = group && !planes && (!view.bounded || inside);
                candidates += n;
                stats.local_plane_budget += u64(std::popcount(planes)) * n;
                if (view.bounded && !inside)
                    stats.local_radius_tests += n;
                if (all) {
                    accepted |= bit;
                    continue;
                }
                tested |= bit;
                classified += n;
                current[v] = static_cast<u8>(planes | (view.bounded && !inside ? 0x80u : 0u));
            }
            if (!(accepted | tested))
                continue;
            // Balance by sphere/view tests, keeping broad multi-copy ranges
            // parallel even though each sphere is now loaded only once.
            const u32 per_copy = static_cast<u32>(std::popcount(tested));
            const u32 step = local_chunk / std::max(per_copy, 1u);
            for (u32 begin = piece.begin; begin < piece.end;) {
                const u32 count = std::min(step, piece.end - begin);
                const auto* spheres =
                    ref.cached_spheres ? ref.cached_spheres : _world_spheres.data() + ref.sphere_first;
                const std::size_t r = ranges.size();
                ranges.push_back({spheres + begin, accepted, tested, mask_count, piece.ref, begin, count});
                operations.insert(operations.end(), current.begin(), current.begin() + views);
                counts.resize((r + 1) * views, 0);
                for (u64 bits = accepted; bits; bits &= bits - 1)
                    counts[r * views + std::countr_zero(bits)] = count;
                if (tested)
                    mask_count += count;
                in_batch += count * per_copy;
                if (in_batch >= local_chunk) {
                    batches.push_back(static_cast<u32>(ranges.size()));
                    in_batch = 0;
                }
                begin += count;
            }
        }
        if (batches.back() != ranges.size())
            batches.push_back(static_cast<u32>(ranges.size()));
        std::vector<u64> visibility(mask_count);
        const auto gather_batch = [&](u32 b) {
            for (u32 r = batches[b]; r < batches[b + 1]; ++r) {
                const auto& range = ranges[r];
                if (!range.tested)
                    continue;
                u32 i = 0;
                if constexpr (sphere_cull4::available) {
                    constexpr std::array<u8, 16> ones{0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4};
                    for (; range.count - i >= 4; i += 4) {
                        const sphere_cull4::Packet packet{range.spheres + i};
                        std::array<u64, 4> masks;
                        masks.fill(range.accepted);
                        for (u64 bits = range.tested; bits; bits &= bits - 1) {
                            const u32 v = std::countr_zero(bits);
                            const u8 op = operations[std::size_t(r) * views + v];
                            u32 seen = op == full_operations[v]
                                           ? tests[v]->mask(packet)
                                           : tests[v]->mask(packet, static_cast<u8>(op & 0x7f), (op & 0x80) != 0);
                            if (!seen)
                                continue;
                            counts[std::size_t(r) * views + v] += ones[seen];
                            const u64 bit = u64{1} << v;
                            while (seen) {
                                masks[std::countr_zero(seen)] |= bit;
                                seen &= seen - 1;
                            }
                        }
                        std::copy(masks.begin(), masks.end(), visibility.begin() + range.first + i);
                    }
                }
                for (; i < range.count; ++i) {
                    const Vec4f& sphere = range.spheres[i];
                    const Vec3f c{sphere.x, sphere.y, sphere.z};
                    u64 mask = range.accepted;
                    for (u64 bits = range.tested; bits; bits &= bits - 1) {
                        const u32 v = std::countr_zero(bits);
                        const auto& view = _local_views[view_indices[v]];
                        const u8 op = operations[std::size_t(r) * views + v];
                        if (op & 0x80) {
                            const Vec3f d = c - view.centre;
                            const f32 reach = sphere.w + view.radius;
                            if (dot(d, d) > reach * reach)
                                continue;
                        }
                        bool inside = true;
                        u32 planes = op & 0x7f;
                        while (planes) {
                            const auto& p = view.frustum.planes[std::countr_zero(planes)];
                            planes &= planes - 1;
                            if (p.x * c.x + p.y * c.y + p.z * c.z + p.w < -sphere.w) {
                                inside = false;
                                break;
                            }
                        }
                        if (inside) {
                            mask |= u64{1} << v;
                            ++counts[std::size_t(r) * views + v];
                        }
                    }
                    visibility[range.first + i] = mask;
                }
            }
        };
        if (jobs && batches.size() > 2 && classified >= 4 * local_chunk)
            jobs->parallel_for(static_cast<i32>(batches.size() - 1), [&](i32 b) { gather_batch(static_cast<u32>(b)); });
        else
            for (u32 b = 0; b + 1 < batches.size(); ++b)
                gather_batch(b);
        stats.local_candidates = candidates;
        stats.local_instance_tests = classified;
        stats.local_group_accepted = candidates - classified;
        stats.local_bucket_bytes = visibility.capacity() * sizeof(u64);
        stats.local_task_bytes = ranges.capacity() * sizeof(LiveRange) + operations.capacity() * sizeof(u8) +
                                 counts.capacity() * sizeof(u32);
        std::size_t accepted = 0;
        for (u32 v = 0; v < views; ++v) {
            const u32 index = view_indices[v];
            u32 rows = 0, last = ~0u;
            for (std::size_t r = 0; r < ranges.size(); ++r) {
                const u32 count = counts[r * views + v];
                accepted += count;
                if (count && last != ranges[r].ref) {
                    ++rows;
                    last = ranges[r].ref;
                }
            }
            if (!deferred[index]) {
                accepted += plans[index] ? plans[index]->copies.size() : 0;
                rows += plans[index] ? static_cast<u32>(plans[index]->rows.size()) : 0;
            }
            found[index].reserve(rows);
        }
        found_copies.resize(accepted);
        std::size_t next = 0;
        for (u32 v = 0; v < views; ++v) {
            const u32 index = view_indices[v];
            u32 row = 0;
            const auto append_cached = [&](u32 before) {
                if (!plans[index] || deferred[index])
                    return;
                const auto& plan = *plans[index];
                while (row < plan.rows.size() && plan.rows[row].ref < before) {
                    const auto& cached = plan.rows[row++];
                    found[index].push_back({cached.ref, 0, {found_copies.data() + next, cached.count}, false, {}});
                    std::copy_n(plan.copies.data() + cached.first, cached.count, found_copies.data() + next);
                    next += cached.count;
                }
            };
            for (std::size_t r = 0; r < ranges.size();) {
                const std::size_t begin = r;
                const u32 ref = ranges[r].ref;
                append_cached(ref);
                u32 count = 0;
                do {
                    count += counts[r * views + v];
                    ++r;
                } while (r < ranges.size() && ranges[r].ref == ref);
                if (!count)
                    continue;
                found[index].push_back({ref, 0, {found_copies.data() + next, count}, false, {}});
                const u64 bit = u64{1} << v;
                for (std::size_t k = begin; k < r; ++k) {
                    auto& range = ranges[k];
                    const u32 kept = counts[k * views + v];
                    counts[k * views + v] = static_cast<u32>(next); // reuse counts as output cursors
                    next += kept;
                    if (kept == range.count) {
                        range.accepted |= bit;
                        range.tested &= ~bit;
                    }
                }
            }
            append_cached(~0u);
        }
        assert(next == accepted);
        // Spans are already laid out in view/ref order. Scatter each caster's
        // source index once to its accepted views, rather than rereading the
        // visibility stream for every map. Each span still receives ascending
        // copy indices, including across independently classified chunks.
        for (std::size_t r = 0; r < ranges.size(); ++r) {
            const auto& range = ranges[r];
            for (u64 bits = range.accepted; bits; bits &= bits - 1) {
                u32& cursor = counts[r * views + std::countr_zero(bits)];
                std::iota(found_copies.begin() + cursor, found_copies.begin() + cursor + range.count, range.begin);
                cursor += range.count;
            }
            if (range.tested)
                for (u32 i = 0; i < range.count; ++i)
                    for (u64 bits = visibility[range.first + i] & range.tested; bits; bits &= bits - 1)
                        found_copies[counts[r * views + std::countr_zero(bits)]++] = range.begin + i;
        }
        return true;
    };
    const auto find_copies = [&]() {
        struct GatherTask {
            u32 view, ref, begin, end;
            std::size_t first;
            u32 counts{};
            u8 plane_mask = 0;
            u8 flags = 0, reach_mask = 0; // bit 0: radius inside, bit 1: accept all
            u8 count_bucket = 0;          // single bucket, or rejected: counts indexes the rare multi-LOD array
        };
        static_assert(sizeof(GatherTask) <= 32);
        std::vector<u32> level_counts;
        u32 level_words = 0;
        const auto count_at = [&](GatherTask& task, u32 bucket) -> u32& {
            return task.count_bucket == rejected ? level_counts[task.counts + bucket] : task.counts;
        };
        const auto count_of = [&](const GatherTask& task, u32 bucket) -> u32 {
            if (task.count_bucket == rejected)
                return bucket < _refs[task.ref].levels ? level_counts[task.counts + bucket] : 0u;
            return task.count_bucket == bucket ? task.counts : 0u;
        };
        std::vector<GatherTask> tasks;
        tasks.reserve(fresh_views * sphere_pieces.size() + cached_views * dynamic_pieces.size());
        std::size_t candidates = 0, classified = 0;
        std::vector<u32> batches{0};
        u32 in_batch = 0;
        for (u32 v = 0; v < _local_views.size(); ++v) {
            if (!_local_views[v].wanted)
                continue;
            for (const Piece2& piece : hits[v] ? dynamic_pieces : sphere_pieces) {
                const CullGroup* group =
                    !ctx.portal_shadow_pass && piece.group != ~0u ? &_cull_groups[piece.group] : nullptr;
                if (group && !(group->local_mask & (u64{1} << v))) {
                    stats.local_group_rejected += piece.end - piece.begin;
                    continue;
                }
                const LocalView& view = _local_views[v];
                const DrawRef& ref = _refs[piece.ref];
                const u32 n = piece.end - piece.begin;
                const u8 planes = group ? group->local_planes[v] : static_cast<u8>((1u << view.frustum.count) - 1);
                const bool radius_inside = group && (group->local_radius_inside & (u64{1} << v));
                const bool accept_all = group && !planes && (!view.bounded || radius_inside) &&
                                        (!view.moon || !culled) && ref.levels == 1 && !ref.clustered;
                const bool clustered = ref.clustered && ctx.lod[0].on;
                const u8 count_bucket = clustered ? cut_bucket : ref.levels > 1 ? rejected : 0;
                const GpuFrustum& reach = view.single_map ? camera : view.slice;
                const u8 reach_mask = group && view.moon ? group->moon_reach_planes[view.layer]
                                                         : static_cast<u8>((1u << reach.count) - 1);
                tasks.push_back({v,
                                 piece.ref,
                                 piece.begin,
                                 piece.end,
                                 classified,
                                 {},
                                 planes,
                                 static_cast<u8>((radius_inside ? 1u : 0u) | (accept_all ? 2u : 0u)),
                                 reach_mask,
                                 count_bucket});
                {
                    if (count_bucket == rejected) {
                        tasks.back().counts = level_words;
                        level_words += ref.levels;
                    }
                }
                candidates += n;
                if (accept_all)
                    count_at(tasks.back(), 0) = n;
                else {
                    classified += n;
                    in_batch += n;
                    if (ref.direct)
                        static_tests[v] += n;
                }
                stats.local_plane_budget += static_cast<u64>(group ? std::popcount(planes) : view.frustum.count) * n;
                if (view.bounded && !radius_inside)
                    stats.local_radius_tests += n;
                if (in_batch >= local_chunk) {
                    batches.push_back(static_cast<u32>(tasks.size()));
                    in_batch = 0;
                }
            }
        }
        // One allocation, with exactly the required level counters: even an all-LOD
        // scene needs at most 32 extra bytes per 32-byte task, without vector growth slack.
        level_counts.resize(level_words, 0u);
        if (batches.back() != tasks.size())
            batches.push_back(static_cast<u32>(tasks.size()));
        stats.local_candidates = candidates;
        stats.local_instance_tests = classified;
        stats.local_group_accepted = candidates - classified;
        stats.local_bucket_bytes = classified;
        std::vector<u8> buckets(classified, rejected);
        const auto gather = [&]<bool four>(GatherTask& task) {
            if (task.flags & 2u)
                return; // counts and contiguous accepted range are already known
            const LocalView& view = _local_views[task.view];
            const DrawRef& ref = _refs[task.ref];
            const u32 levels = std::max(ref.levels, 1u);
            const bool clustered = ref.clustered && ctx.lod[0].on;
            // Independent props need one scalar test, not a compacted frustum
            // and the multi-copy/LOD gather setup. Visit the same active planes
            // in their original order, with the same radius and plane arithmetic.
            if (task.end - task.begin == 1 && ref.levels <= 1 && !clustered && !view.moon) {
                const Vec4f& sp =
                    ref.cached_spheres ? ref.cached_spheres[task.begin] : _world_spheres[ref.sphere_first + task.begin];
                const Vec3f c{sp.x, sp.y, sp.z};
                if (view.bounded && !(task.flags & 1u)) {
                    const Vec3f d = c - view.centre;
                    const f32 reach = sp.w + view.radius;
                    if (dot(d, d) > reach * reach)
                        return;
                }
                u32 planes = task.plane_mask;
                while (planes) {
                    const Vec4f& p = view.frustum.planes[std::countr_zero(planes)];
                    planes &= planes - 1;
                    if (p.x * c.x + p.y * c.y + p.z * c.z + p.w < -sp.w)
                        return;
                }
                buckets[task.first] = 0;
                ++task.counts;
                return;
            }
            // Compact the active planes once per range, keeping their original order
            // and arithmetic. The hot loop reads a short contiguous frustum, not a bitset.
            GpuFrustum subset;
            const GpuFrustum* frustum = &view.frustum;
            if (task.plane_mask != (1u << view.frustum.count) - 1) {
                for (u32 k = 0; k < view.frustum.count; ++k)
                    if (task.plane_mask & (1u << k))
                        subset.planes[subset.count++] = view.frustum.planes[k];
                frustum = &subset;
            }
            const Vec4f* spheres = ref.cached_spheres ? ref.cached_spheres : _world_spheres.data() + ref.sphere_first;
            const bool test_radius = view.bounded && !(task.flags & 1u);
            const GpuFrustum& reach = view.single_map ? camera : view.slice;
            std::optional<GpuFrustum> reach_planes;
            if (view.moon && culled)
                reach_planes = reach_subset(reach, task.reach_mask);
            const auto accept = [&](u32 i) {
                const Vec4f& sp = spheres[i];
                const Vec3f c{sp.x, sp.y, sp.z};
                const f32 rad = sp.w;
                if (view.moon && culled) {
                    // As the sun's: the shadow of the copy must be able to fall in the camera's view (its slice's
                    // depths with cascades).
                    {
                        shadow_reach::Sweep sweep{moon_rays[view.layer], c, rad};
                        if (!reach_in(*reach_planes, sweep))
                            return;
                    }
                }
                if (clustered) {
                    buckets[task.first + i - task.begin] = cut_bucket;
                    ++count_at(task, cut_bucket);
                    return;
                }
                const u32 level = ref.levels > 1 ? std::min<u32>(_level_of[base[task.ref] + i], levels - 1) : 0u;
                buckets[task.first + i - task.begin] = static_cast<u8>(level);
                ++count_at(task, level);
            };
            u32 i = task.begin;
            if constexpr (four) {
                const sphere_cull4::Test test{
                    {frustum->planes.data(), frustum->count}, view.centre, view.radius, test_radius};
                const bool one_bucket = (clustered || ref.levels <= 1) && !(view.moon && culled);
                const u8 bucket = clustered ? cut_bucket : 0;
                for (; task.end - i >= 4; i += 4) {
                    u32 mask = test.mask(spheres + i);
                    if (one_bucket) {
                        count_at(task, bucket) += static_cast<u32>(std::popcount(mask));
                        if (mask == 15)
                            std::fill_n(buckets.begin() + task.first + i - task.begin, 4, bucket);
                        else
                            while (mask) {
                                const u32 k = std::countr_zero(mask);
                                mask &= mask - 1;
                                buckets[task.first + i + k - task.begin] = bucket;
                            }
                    } else
                        while (mask) {
                            const u32 k = std::countr_zero(mask);
                            mask &= mask - 1;
                            accept(i + k);
                        }
                }
            }
            for (; i < task.end; ++i) {
                const Vec4f& sp = spheres[i];
                const Vec3f c{sp.x, sp.y, sp.z};
                const f32 rad = sp.w;
                if (test_radius) {
                    const Vec3f d = c - view.centre;
                    const f32 reach = rad + view.radius;
                    if (dot(d, d) > reach * reach) {
                        continue;
                    }
                }
                if (!sphere_in(*frustum, c, rad)) {
                    continue;
                }
                accept(i);
            }
        };
        const auto gather_batch = [&](u32 batch) {
            for (u32 t = batches[batch]; t < batches[batch + 1]; ++t) {
                // Tiny terrain draws keep their scalar loop and do not prepare SIMD planes.
                if (sphere_cull4::available && tasks[t].end - tasks[t].begin >= 16)
                    gather.template operator()<true>(tasks[t]);
                else
                    gather.template operator()<false>(tasks[t]);
            }
        };
        if (jobs && batches.size() > 2 && classified >= 4 * local_chunk) {
            jobs->parallel_for(static_cast<i32>(batches.size() - 1), [&](i32 b) { gather_batch(static_cast<u32>(b)); });
        } else {
            for (u32 b = 0; b + 1 < batches.size(); ++b)
                gather_batch(b);
        }
        // Put together in the original (view, draw, level, copy) order. Size the backing store
        // before creating Found spans; cache decisions and cluster cuts must not invalidate them.
        std::size_t accepted = 0;
        std::array<std::size_t, view_limit> found_rows{};
        u32 previous_view = ~0u, previous_ref = ~0u, buckets_seen = 0;
        for (const GatherTask& task : tasks) {
            if (task.view != previous_view || task.ref != previous_ref) {
                previous_view = task.view;
                previous_ref = task.ref;
                buckets_seen = 0;
            }
            {
                if (task.count_bucket != rejected) {
                    accepted += task.counts;
                    if (task.counts && !buckets_seen) {
                        ++found_rows[task.view];
                        buckets_seen = 1u << task.count_bucket;
                    }
                    continue;
                }
            }
            for (u32 l = 0; l <= max_mesh_levels; ++l) {
                const u32 count = count_of(task, l);
                accepted += count;
                if (count && !(buckets_seen & (1u << l))) {
                    ++found_rows[task.view];
                    buckets_seen |= 1u << l;
                }
            }
        }
        for (u32 v = 0; v < _local_views.size(); ++v) {
            if (hits[v] && !deferred[v]) {
                accepted += plans[v]->copies.size();
                found_rows[v] += plans[v]->rows.size();
            }
            // Tasks are ordered by view/ref, and pieces of one ref share each
            // nonempty level bucket. Reserve those rows once instead of moving
            // thousands of cached static rows through repeated vector growth.
            found[v].reserve(found_rows[v]);
        }
        stats.local_task_bytes =
            tasks.capacity() * sizeof(GatherTask) + level_counts.capacity() * sizeof(level_counts[0]);
        found_copies.resize(accepted);
        std::size_t next = 0;
        std::size_t t = 0;
        for (u32 v = 0; v < _local_views.size(); ++v) {
            u32 row = 0;
            const auto append_cached = [&](u32 before) {
                if (!hits[v] || deferred[v])
                    return;
                const auto& plan = *plans[v];
                while (row < plan.rows.size() && plan.rows[row].ref < before) {
                    const auto& cached = plan.rows[row++];
                    found[v].push_back({cached.ref, 0, {found_copies.data() + next, cached.count}, false, {}});
                    std::copy_n(plan.copies.data() + cached.first, cached.count, found_copies.data() + next);
                    next += cached.count;
                }
            };
            while (t < tasks.size() && tasks[t].view == v) {
                const std::size_t begin = t;
                const u32 r = tasks[t].ref;
                append_cached(r);
                {
                    // Most meshes (including cluster cuts) use one bucket. Avoid nine counters
                    // and their reductions/prefixes for every tiny terrain draw/view pair.
                    if (tasks[t].count_bucket != rejected) {
                        u32 count = 0;
                        for (; t < tasks.size() && tasks[t].view == v && tasks[t].ref == r; ++t)
                            count += tasks[t].counts;
                        if (!count)
                            continue;
                        found[v].push_back(
                            {r, 0, {found_copies.data() + next, count}, tasks[begin].count_bucket == cut_bucket, {}});
                        for (std::size_t k = begin; k < t; ++k) {
                            const GatherTask& task = tasks[k];
                            if (!task.counts)
                                continue;
                            if (task.counts == task.end - task.begin) {
                                std::iota(found_copies.begin() + next, found_copies.begin() + next + task.counts,
                                          task.begin);
                                next += task.counts;
                            } else {
                                for (u32 i = task.begin; i < task.end; ++i)
                                    if (buckets[task.first + i - task.begin] != rejected)
                                        found_copies[next++] = i;
                            }
                        }
                        continue;
                    }
                }
                std::array<u32, max_mesh_levels + 1> counts{};
                for (; t < tasks.size() && tasks[t].view == v && tasks[t].ref == r; ++t) {
                    for (u32 l = 0; l <= max_mesh_levels; ++l)
                        counts[l] += count_of(tasks[t], l);
                }
                std::array<std::size_t, max_mesh_levels + 1> cursor{};
                const auto add = [&](u32 bucket, bool clustered) {
                    cursor[bucket] = next;
                    if (!counts[bucket])
                        return;
                    found[v].push_back(
                        {r, clustered ? 0u : bucket, {found_copies.data() + next, counts[bucket]}, clustered, {}});
                    next += counts[bucket];
                };
                add(cut_bucket, true);
                for (u32 l = 0; l < std::max(_refs[r].levels, 1u); ++l)
                    add(l, false);
                for (std::size_t k = begin; k < t; ++k) {
                    const GatherTask& task = tasks[k];
                    if (task.flags & 2u) {
                        const u32 n = task.end - task.begin;
                        std::iota(found_copies.begin() + cursor[0], found_copies.begin() + cursor[0] + n, task.begin);
                        cursor[0] += n;
                        continue;
                    }
                    for (u32 i = task.begin; i < task.end; ++i) {
                        const u8 bucket = buckets[task.first + i - task.begin];
                        if (bucket != rejected)
                            found_copies[cursor[bucket]++] = i;
                    }
                }
            }
            append_cached(~0u);
        }
    };
    if (!find_live_copies())
        find_copies();

    // Keep source-relative copy indices. Later packing rewrites its backing
    // spans to current GPU table slots, and must never mutate the saved plan.
    for (u32 v = 0; v < _local_views.size(); ++v) {
        if (!plans[v] || hits[v] || !ready[v])
            continue;
        auto& plan = *plans[v];
        u32 rows = 0, copies = 0;
        for (const auto& f : found[v])
            if (_refs[f.ref].direct) {
                ++rows;
                copies += static_cast<u32>(f.copies.size());
            }
        const u64 bytes = u64(rows) * sizeof(LocalGatherCache::Row) + u64(copies) * sizeof(u32);
        if (bytes > gather_budget - _local_gather_bytes)
            continue;
        std::vector<LocalGatherCache::Row>(rows).swap(plan.rows);
        std::vector<u32>(copies).swap(plan.copies);
        u32 row = 0, next = 0;
        for (const auto& f : found[v])
            if (_refs[f.ref].direct) {
                const u32 count = static_cast<u32>(f.copies.size());
                plan.rows[row++] = {f.ref, next, count};
                std::copy(f.copies.begin(), f.copies.end(), plan.copies.begin() + next);
                next += count;
            }
        plan.tests = static_tests[v];
        plan.rigid = std::all_of(plan.rows.begin(), plan.rows.end(),
                                 [&](const auto& row) { return static_shadow_ref(_refs[row.ref], ctx.scene); });
        plan.valid = true; // an empty selection is also reusable
        _local_gather_bytes += plan.bytes();
        ++stats.local_gather_cache_builds;
    }
    stats.local_gather_cache_bytes = _local_gather_bytes;

    // Exact: the bytes a view's draw is a function of. The same bytes as in the cache, the same picture.
    const u64 generation_local = _local_generation, generation_moon = _moon_generation,
              generation_gi = _gi_sun_generation;
    u32 drawing = 0;
    for (u32 v = 0; v < _local_views.size(); ++v) {
        LocalView& view = _local_views[v];
        view.drawn = view.cached = false;
        if (!view.wanted) {
            continue;
        }
        if (ctx.public_local) {
            view.drawn = true;
            ++drawing;
            continue;
        }
        LocalCache& cache = _local_cache[view.cache];
        const LocalCache::Array array = view.portal_sun ? LocalCache::Array::Sun
                                        : view.moon     ? LocalCache::Array::Moon
                                        : view.gi_sun   ? LocalCache::Array::Gi
                                                        : LocalCache::Array::Local;
        const auto* particles = particle_cast_view(view.view_projection);
        // (The GI's sun map always: the GI's own, and the map kept is the one it would draw again.)
        bool cacheable = (cache_on || ctx.shadow_history || view.gi_sun) && (!particles || !particles->unstable);
        if (cacheable) {
            std::vector<u8>& bytes = _local_payload;
            bytes.clear();
            CacheBytes payload{bytes};
            payload.value(view.portal_sun ? _shadow_generation
                          : view.moon     ? generation_moon
                          : view.gi_sun   ? generation_gi
                                          : generation_local);
            if (view.portal_sun) {
                payload.value(ctx.portal_sun.count);
                payload.append(ctx.portal_sun.lights.data(), ctx.portal_sun.count * sizeof(PortalSunLight));
            }
            payload.value(view.layer);
            payload.value(view.clip);
            payload.value(view.x);
            payload.value(view.y);
            payload.value(view.size);
            payload.value(particles ? particles->key : u64{0});
            payload.append(view.view_projection.m, sizeof(view.view_projection.m));
            if (compact[v]) {
                const auto& key = plans[v]->key;
                payload.value(key.scene);
                payload.value(key.revision);
                payload.value(key.refs);
                payload.value(key.kind);
                payload.value(key.culled);
                payload.value(key.bounded);
                payload.value(key.radius);
                payload.value(key.centre);
                payload.value(key.frustum.count);
                payload.append(key.frustum.planes.data(), key.frustum.count * sizeof(Vec4f));
            }
            for (const Found& f : found[v]) {
                const DrawRef& ref = _refs[f.ref];
                const Material3D& m = ref.draw->material;
                const auto* texture = m.blend == Blend3D::Mask
                                          ? dynamic_cast<const GpuTextureBackend*>(m.texture.backend().get())
                                          : nullptr;
                if (m.blend == Blend3D::Mask && texture && texture->premultiplied()) {
                    cacheable = false; // a render target: drawn into without a trace
                    break;
                }
                payload.value(ref.mesh->serial);
                payload.value(ref.mesh->content);
                payload.value(f.level);
                payload.value(static_cast<u32>(f.copies.size()));
                payload.value(ref.skinned);
                payload.value(m.double_sided);
                payload.value(m.blend);
                if (const auto* surface = shadow_surface(m, ref.skinned);
                    surface && !surface_key(payload, m, surface, shadow_time(ctx.scene, m), _offset_eye,
                                            _offset_forward, surface_maps(m))) {
                    cacheable = false;
                    break;
                }
                if (m.blend == Blend3D::Mask) {
                    cutout_key(payload, m);
                    shadow_sampler_key(payload, m, texture, _anisotropy, _lod_bias);
                    payload.value(texture);
                    payload.value(texture ? texture->version() : u64{0});
                }
                for (const u32 i : f.copies) {
                    payload.append(ref.instances[i].transform.m, sizeof(f32) * 16);
                    if (m.blend == Blend3D::Mask)
                        payload.value(ref.instances[i].tint.a);
                    if (ref.skinned) {
                        payload.append(ref.joints + ref.skin_first[i], ref.mesh->skin_bounds.size() * sizeof(Mat4f));
                    }
                }
                if (f.clustered) {
                    // The cut is a function of these and the hierarchy (the view's matrix and size are in already): not
                    // made for a map kept.
                    payload.value(ctx.lod[0].pixels);
                    payload.value(ctx.lod[0].force);
                }
            }
            if (cacheable) {
                const bool same = cache.valid && cache.compact == bool(compact[v]) && cache.payload == bytes;
                if (ctx.shadow_history && (!same || !cache.fingerprinted)) {
                    // Views share map slots, but each view's temporal identity
                    // follows its own content even after another view used it.
                    cache.revision = 1469598103934665603ull;
                    taa_hash(cache.revision, bytes.data(), bytes.size());
                    cache.fingerprinted = true;
                } else if (!same) {
                    ++cache.revision;
                    cache.fingerprinted = false;
                }
                if (cache_on && same) {
                    view.cached = true;
                    // Portal phases share one image. Keep both selections ready;
                    // the pair may only be reused when neither phase changed.
                    if (!view.portal_sun) {
                        ++stats.local_shadow_cached;
                        continue;
                    }
                }
                cache.payload.swap(bytes);
                cache.compact = compact[v];
                cache.valid = true;
            }
        }
        if (!cacheable) {
            ++cache.revision;
            cache.fingerprinted = false;
            cache.valid = false;
        }
        // What was kept where this is drawn is gone: the places are laid out afresh each render, for the lights it
        // sees, so a light not seen now may have its map there (and find its entry unchanged when it is seen again).
        overwrite_local(array, view.layer, view.x, view.y, view.size, &cache);
        cache.array = array;
        cache.layer = view.layer;
        cache.x = view.x;
        cache.y = view.y;
        cache.size = view.size;
        view.drawn = true;
        ++drawing;
    }
    // Admit stable mixed spot/point maps only after observing the same exact
    // source/projection twice. Mutable batches, poses and surfaces stay live.
    bool static_active = false, static_atlas = false;
    for (u32 v = 0; v < _local_views.size(); ++v) {
        LocalView& view = _local_views[v];
        view.static_cached = view.static_build = false;
        if (ctx.public_local || !cache_on || !view.drawn || view.moon || view.gi_sun ||
            view.cache >= _local_static_cache.size() || !_shadow_restore_shader)
            continue;
        bool fixed = compact[v] && !plans[v]->rows.empty(), live = false;
        for (const Found& f : found[v])
            (_local_static_refs[f.ref] ? fixed : live) = true;
        const auto* particles = particle_cast_view(view.view_projection);
        live = live || (particles && !particles->ranges.empty());
        if (!fixed || !live)
            continue; // Whole-map caching already handles maps containing only unchanged geometry.
        static_active = true;
        auto& cache = _local_static_cache[view.cache];
        std::vector<u8>& bytes = _local_payload;
        bytes.clear();
        CacheBytes key{bytes};
        key.value(ctx.scene.draw_identity());
        key.value(ctx.scene.draw_layout_revision());
        key.value(_local_generation);
        key.value(ctx.scene.cull);
        key.value(view.layer);
        key.value(view.x);
        key.value(view.y);
        key.value(view.size);
        key.value(view.kind);
        key.value(view.bounded);
        key.value(view.radius);
        key.value(view.centre);
        key.value(view.frustum.count);
        key.append(view.frustum.planes.data(), view.frustum.count * sizeof(Vec4f));
        key.append(view.view_projection.m, sizeof(view.view_projection.m));
        const bool same = cache.observed && cache.payload == bytes;
        if (!same) {
            cache.payload.assign(bytes.begin(), bytes.end());
            cache.observed = true;
            cache.valid = false;
            cache.layer = view.layer;
            cache.x = view.x;
            cache.y = view.y;
            cache.size = view.size;
        } else {
            view.static_cached = cache.valid;
            view.static_build = !cache.valid;
            static_atlas = true;
        }
    }
    if (!ctx.public_local) {
        if (static_active)
            _local_static_idle = 0;
        else if (_local_static_map && ++_local_static_idle >= 120)
            clear_local_static();
        if (static_atlas && !ensure_local_static_map())
            for (auto& view : _local_views)
                view.static_cached = view.static_build = false;
    }
    // The cuts of the clustered copies, for the maps to be drawn (a map kept has not had them made).
    std::size_t output_copies = 0;
    for (u32 v = 0; v < _local_views.size(); ++v) {
        const LocalView& view = _local_views[v];
        if (!view.drawn) {
            continue;
        }
        if (deferred[v])
            output_copies += plans[v]->copies.size();
        for (Found& f : found[v]) {
            if (!f.clustered) {
                output_copies += f.copies.size();
                continue;
            }
            const DrawRef& ref = _refs[f.ref];
            const LodView& lv = ctx.lod[0];
            f.run_first = static_cast<u32>(_local_runs.size());
            u32 kept = 0;
            for (const u32 i : f.copies) {
                // The map is an image: the error is judged in its texels, from where the light is.
                ClusterCutView3D cv;
                cv.transform = ref.instances[i].transform;
                cv.eye = view.eye;
                cv.forward = view.axis;
                cv.orthographic = view.moon || view.gi_sun || view.portal_sun;
                cv.per_unit = view.per_unit;
                cv.pixels = lv.pixels;
                cv.nearest = view.near_plane;
                cv.force_depth = lv.force;
                select_clusters(*ref.mesh->clusters, cv, ViewCull{&view.frustum}, picks, seen, stack);
                u32 triangles = 0;
                for (const SelectedCluster3D& pick : picks) {
                    triangles += ref.mesh->clusters->clusters[pick.cluster].triangle_count;
                }
                if (triangles == 0) {
                    continue;
                }
                const u32 first = static_cast<u32>(_local_cluster_indices.size());
                _local_cluster_indices.resize(first + triangles * 3u);
                u32 at = first;
                for (const SelectedCluster3D& pick : picks) {
                    ref.mesh->clusters->append_indices(pick.cluster, _local_cluster_indices.data() + at);
                    at += ref.mesh->clusters->clusters[pick.cluster].triangle_count * 3u;
                }
                f.copies[kept++] = i;
                _local_runs.push_back({first, triangles * 3u});
            }
            f.copies = f.copies.first(kept);
            output_copies += kept;
        }
        // A clustered draw none of whose copies has a triangle in the view has nothing to draw.
        std::erase_if(found[v], [](const Found& f) { return f.copies.empty(); });
    }
    // Only the maps the cache has drawn from before are `valid`: a map not drawn at all (a face not wanted) keeps its
    // entry.
    stats.local_shadow_maps = 0;
    for (const LocalView& view : _local_views) {
        stats.local_shadow_maps += view.wanted ? 1u : 0u;
    }
    stats.local_shadow_drawn = drawing;
    if (drawing == 0) {
        stats.local_copy_bytes =
            (_local_selection_list.capacity() + _local_list.capacity() + _local_batch_refs.capacity() +
             _local_batch_slots.capacity() + _local_batch_destinations.capacity()) *
                sizeof(u32) +
            _local_batch_entries.capacity() * sizeof(LocalEntry) + _local_spans.capacity() * sizeof(LocalSpan);
        stats.local_slot_bytes = _local_slot.capacity() * sizeof(u32);
        return;
    }

    // Visibility/LOD no longer needs the original prefixes. Retained draws index their
    // own GPU table directly and never need a slot in the streamed instance union.
    {
        for (u32 r = 0; r < _refs.size(); ++r)
            base[r + 1] = base[r] + (_refs[r].retained == ~0u ? _refs[r].draw->count : 0u);
        if (_local_slot.capacity() > std::max<std::size_t>(4096, std::size_t(base.back()) * 2))
            std::vector<u32>().swap(_local_slot);
    }
    // The union of the copies the drawn views use, a list for each (view, draw, level).
    _local_slot.assign(base.back(), ~0u);
    stats.local_slot_bytes = _local_slot.capacity() * sizeof(u32);
    _local_copies.clear();
    _local_joint_list.clear();
    _local_list.resize(output_copies);
    if (_local_spans.capacity() > std::max<std::size_t>(4096, _local_spans.size() * 2))
        std::vector<LocalSpan>().swap(_local_spans);
    _local_spans.clear();
    const auto copy_span = [](u32* out, const u32* copies, u32 count, u32 base) {
        if (count == 1)
            *out = base + *copies;
        else if (!base)
            std::copy_n(copies, count, out);
        else
            for (u32 i = 0; i < count; ++i)
                out[i] = base + copies[i];
    };
    u32 union_count = 0;
    bool skinned_in_use = false;
    std::size_t written = 0;
    const auto slot_of = [&](u32 r, u32 i) {
        if (_refs[r].retained != ~0u)
            return _refs[r].retained_first + i;
        u32& slot = _local_slot[base[r] + i];
        if (slot == ~0u) {
            const DrawRef& ref = _refs[r];
            slot = union_count++;
            _local_copies.push_back({r, i});
            _local_joint_list.push_back(ref.skinned ? ref.joint_base + ref.skin_first[i] : 0u);
        }
        return slot;
    };
    // Intern shadow state once per source ref. Sorting the light maps then
    // compares small integer IDs instead of repeatedly visiting large DrawRefs.
    struct BatchKey {
        u64 mesh;
        std::uintptr_t texture;
        u32 retained, cutoff, state, sampling;
        bool operator==(const BatchKey&) const = default;
    };
    struct BatchHash {
        std::size_t operator()(const BatchKey& k) const {
            u64 h = (k.mesh ^ k.texture) * 0x9e3779b97f4a7c15ull;
            h = (h ^ k.retained) * 0x9e3779b97f4a7c15ull;
            h = (h ^ k.cutoff) * 0x9e3779b97f4a7c15ull;
            h = (h ^ k.state) * 0x9e3779b97f4a7c15ull;
            h = (h ^ k.sampling) * 0x9e3779b97f4a7c15ull;
            return static_cast<std::size_t>(h ^ (h >> 32));
        }
    };
    std::unordered_map<BatchKey, u32, BatchHash> batch_refs;
    batch_refs.reserve(std::min<std::size_t>(_refs.size(), 1024));
    _local_batch_refs.assign(_refs.size(), ~0u);
    const auto batch_of = [&](u32 r) {
        u32& batch = _local_batch_refs[r];
        if (batch != ~0u)
            return batch;
        const DrawRef& ref = _refs[r];
        const Material3D& material = ref.draw->material;
        const bool cutout = material.blend == Blend3D::Mask;
        // A surface can read all its parameters/maps and its per-draw instance
        // ID. Keep that draw intact rather than infer compatibility from the
        // small stock key. Stock cut-outs with UV transforms also need their
        // own uniforms; the key below describes identity UVs only.
        if ((material.surface.backend() && pass_surface(material)) || (cutout && !material.uv_identity()))
            return batch = r;
        // Opaque lighting state is unused. bind_cutout's texture, sampler and
        // cutoff must match; tint alpha is already in each instance's record.
        const BatchKey key{ref.mesh->serial,
                           cutout ? reinterpret_cast<std::uintptr_t>(material.texture.backend().get()) : 0,
                           ref.retained,
                           cutout ? std::bit_cast<u32>(material.alpha_cutoff) : 0,
                           u32(material.double_sided) | (u32(ref.skinned) << 1) | (u32(cutout) << 2) |
                               (u32(!_local_static_refs.empty() && _local_static_refs[r]) << 3) |
                               (cutout ? (u32(material.wrap_u) << 8) | (u32(material.wrap_v) << 16) : 0),
                           cutout ? sampler_identity(material.texture_samplers[0]) : 0};
        batch = batch_refs.try_emplace(key, r).first->second;
        return batch;
    };
    // Compile command counts and source spans first. Once group offsets are
    // known, the sources scatter directly into the final GPU list.
    constexpr u32 batch_window = 128;
    struct Selected {
        const u32* copies;
        u32 ref, level, count, run_first, first;
        bool clustered;
    };
    static_assert(sizeof(Selected) <= 32);
    for (u32 v = 0; v < _local_views.size(); ++v) {
        LocalView& view = _local_views[v];
        view.entry_first = static_cast<u32>(_local_entries.size());
        view.entry_count = 0;
        if (!view.drawn)
            continue;
        const u32 row_count = static_cast<u32>(found[v].size() + (deferred[v] ? plans[v]->rows.size() : 0));
        LocalGatherCache* sort_plan = plans[v] && plans[v]->valid ? plans[v] : nullptr;
        if (row_count && sort_plan && sort_plan->sort_keys.empty()) {
            const u32 windows = (main_refs + batch_window - 1) / batch_window;
            const u64 bytes = u64(main_refs) * (sizeof(u64) + sizeof(u8)) + u64(windows) * sizeof(u16);
            if (bytes <= gather_budget - _local_gather_bytes) {
                const u64 before = sort_plan->bytes();
                std::vector<u64>(main_refs).swap(sort_plan->sort_keys);
                std::vector<u8>(main_refs).swap(sort_plan->sort_order);
                std::vector<u16>(windows).swap(sort_plan->sort_counts);
                _local_gather_bytes += sort_plan->bytes() - before;
            }
        }
        if (sort_plan && sort_plan->sort_keys.size() < row_count)
            sort_plan = nullptr;
        using Program = LocalGatherCache::Program;
        u32 prefix_rows = 0;
        if (deferred[v] && sort_plan) {
            const auto& rows = sort_plan->rows;
            const u32 live = found[v].empty() ? ~0u : found[v].front().ref;
            const auto end = std::lower_bound(rows.begin(), rows.end(), live,
                                              [](const LocalGatherCache::Row& row, u32 ref) { return row.ref < ref; });
            prefix_rows = static_cast<u32>(end - rows.begin()) / batch_window * batch_window;
        }
        bool replay = prefix_rows && sort_plan->program.rows == prefix_rows;
        if (replay)
            for (const auto& group : sort_plan->program.groups) {
                // Visit group leaders in source order, just as full compilation
                // would. Earlier maps may select a different representative.
                const u32 batch = batch_of(group.ref);
                replay = replay && batch == group.batch && _refs[group.ref].direct;
            }
        if (sort_plan && !replay && sort_plan->program.rows) {
            _local_gather_bytes -= sort_plan->program.bytes();
            sort_plan->program = {};
        }
        Program compiled;
        std::unordered_map<u32, u32> program_groups;
        const u32 prefix_first = static_cast<u32>(written);
        const std::size_t prefix_span_first = _local_spans.size();
        bool compile_prefix = false;
        if (prefix_rows && !replay) {
            const auto& last = sort_plan->rows[prefix_rows - 1];
            const u64 bytes = u64(prefix_rows) * (sizeof(Program::Entry) + 2 * sizeof(Program::Group)) +
                              u64(last.first + last.count) * sizeof(u32);
            // Check a conservative bound before building, then admit actual
            // vector capacities. Pressure keeps the ordinary streaming path.
            compile_prefix = bytes <= gather_budget - _local_gather_bytes;
        }
        std::array<Selected, batch_window> selected;
        std::array<u64, batch_window> keys;
        u32 count = 0, offset = 0, window = 0;
        const auto emit_window = [&]() {
            if (!count)
                return;
            std::array<u8, batch_window> order;
            const u8* permutation = order.data();
            const bool same = sort_plan && sort_plan->sort_counts[window] == count &&
                              std::equal(keys.begin(), keys.begin() + count, sort_plan->sort_keys.begin() + offset);
            if (same) {
                ++stats.local_sort_cache_hits;
                stats.local_sort_cached_entries += count;
            } else {
                // Source position breaks ties exactly as the old stable sort.
                std::iota(order.begin(), order.begin() + count, u8{0});
                std::sort(order.begin(), order.begin() + count,
                          [&](u8 a, u8 b) { return keys[a] != keys[b] ? keys[a] < keys[b] : a < b; });
                if (sort_plan) {
                    std::copy_n(keys.data(), count, sort_plan->sort_keys.data() + offset);
                    std::copy_n(order.data(), count, sort_plan->sort_order.data() + offset);
                    sort_plan->sort_counts[window] = static_cast<u16>(count);
                    ++stats.local_sort_cache_misses;
                }
            }
            if (sort_plan)
                permutation = sort_plan->sort_order.data() + offset;
            for (u32 i = 0; i < count; ++i) {
                const Selected& row = selected[permutation[i]];
                const u32 first = static_cast<u32>(written);
                _local_spans.push_back({row.copies, row.count, row.first});
                written += row.count;
                // Cluster runs keep their original per-copy correspondence.
                // Compatible ordinary rows can also merge across windows.
                if (view.entry_count && !row.clustered && !_local_entries.back().clustered &&
                    _local_batch_refs[_local_entries.back().ref] == _local_batch_refs[row.ref] &&
                    _local_entries.back().level == row.level) {
                    _local_entries.back().count += row.count;
                } else {
                    _local_entries.push_back({row.ref, row.level, first, row.count, row.clustered, row.run_first});
                    ++view.entry_count;
                }
            }
            offset += count;
            ++window;
            count = 0;
            if (compile_prefix && offset == prefix_rows) {
                compiled.rows = prefix_rows;
                compiled.copies.resize(written - prefix_first);
                u32 first = 0;
                for (std::size_t i = prefix_span_first; i < _local_spans.size(); ++i) {
                    const LocalSpan& span = _local_spans[i];
                    copy_span(compiled.copies.data() + first, span.copies, span.count, span.base);
                    first += span.count;
                }
                assert(first == compiled.copies.size());
                compiled.entries.resize(view.entry_count);
                for (u32 i = 0; i < view.entry_count; ++i) {
                    const auto& entry = _local_entries[view.entry_first + i];
                    compiled.entries[i] = {entry.ref, entry.list_first - prefix_first, entry.count,
                                           program_groups.at(_local_batch_refs[entry.ref])};
                }
                if (compiled.bytes() <= gather_budget - _local_gather_bytes) {
                    _local_gather_bytes += compiled.bytes();
                    sort_plan->program = std::move(compiled);
                    // Cold compilation can leave many one-copy spans. The
                    // admitted program now owns their contiguous source list.
                    _local_spans.resize(prefix_span_first);
                    _local_spans.push_back(
                        {sort_plan->program.copies.data(), static_cast<u32>(sort_plan->program.copies.size()), 0});
                }
                compile_prefix = false;
            }
        };
        u32 cached_row = 0;
        if (replay) {
            const auto& program = sort_plan->program;
            _local_spans.push_back({program.copies.data(), static_cast<u32>(program.copies.size()), 0});
            for (const auto& entry : program.entries) {
                _local_batch_refs[entry.ref] = program.groups[entry.group].batch;
                _local_entries.push_back(
                    {entry.ref, 0, static_cast<u32>(written) + entry.first, entry.count, false, 0});
            }
            view.entry_count = static_cast<u32>(program.entries.size());
            written += program.copies.size();
            cached_row = offset = program.rows;
            window = offset / batch_window;
            stats.local_sort_cache_hits += window;
            stats.local_sort_cached_entries += offset;
        }
        const auto append_cached = [&](u32 before) {
            if (!deferred[v])
                return;
            const auto& plan = *plans[v];
            while (cached_row < plan.rows.size() && plan.rows[cached_row].ref < before) {
                const auto& row = plan.rows[cached_row++];
                const u32 batch = batch_of(row.ref);
                keys[count] = u64(batch) << 32;
                if (compile_prefix && offset < prefix_rows) {
                    const auto [group, added] = program_groups.try_emplace(batch, compiled.groups.size());
                    if (added)
                        compiled.groups.push_back({row.ref, batch});
                }
                // Cached rows have one level and no skin/cluster runs. The
                // saved indices stay read-only and relative to their source.
                selected[count++] = {
                    plan.copies.data() + row.first, row.ref, 0, row.count, static_cast<u32>(_local_runs.size()),
                    _refs[row.ref].retained_first,  false};
                if (count == batch_window)
                    emit_window();
            }
        };
        for (Found& f : found[v]) {
            append_cached(f.ref);
            keys[count] = (u64(batch_of(f.ref)) << 32) | f.level;
            // Allocate union slots in source order before ordering the window,
            // preserving prepared upload reuse and the old slot/skin layout.
            if (_refs[f.ref].retained == ~0u || _refs[f.ref].retained_first)
                for (u32& i : f.copies)
                    i = slot_of(f.ref, i);
            selected[count++] = {f.copies.data(), f.ref, f.level,    static_cast<u32>(f.copies.size()),
                                 f.run_first,     0,     f.clustered};
            skinned_in_use = skinned_in_use || _refs[f.ref].skinned;
            if (count == batch_window)
                emit_window();
        }
        append_cached(~0u);
        emit_window();
    }
    // Entries and spans cover the same contiguous logical list. Consume source
    // ranges in that order while scattering to each group's final offset.
    std::size_t span_index = 0;
    const u32* source = nullptr;
    u32 available = 0, source_base = 0;
    const auto scatter = [&](u32 out, u32 count) {
        if (count <= available) {
            copy_span(_local_list.data() + out, source, count, source_base);
            source += count;
            available -= count;
            return;
        }
        while (count) {
            if (!available) {
                const LocalSpan& span = _local_spans[span_index++];
                source = span.copies;
                available = span.count;
                source_base = span.base;
            }
            const u32 take = std::min(count, available);
            copy_span(_local_list.data() + out, source, take, source_base);
            source += take;
            available -= take;
            out += take;
            count -= take;
        }
    };
    // Window sorting keeps selection compilation compact. Stock depth-only
    // commands can share their exact state across the whole map: the depth
    // comparison is order independent, and source order within each group is
    // preserved. Special per-draw shaders/cuts remain ordering barriers.
    if (_local_entries.size() >= 128) {
        _local_batch_slots.assign(_refs.size(), ~0u);
        _local_batch_entries.clear();
        _local_batch_entries.reserve(_local_entries.size());
        _local_batch_destinations.resize(_local_entries.size());
        std::size_t next = 0;
        for (LocalView& view : _local_views) {
            const u32 begin = view.entry_first, end = begin + view.entry_count;
            view.entry_first = static_cast<u32>(_local_batch_entries.size());
            const auto ordinary = [&](const LocalEntry& entry) {
                const DrawRef& ref = _refs[entry.ref];
                const Material3D& material = ref.draw->material;
                return !entry.clustered && entry.level == 0 && ref.levels == 1 && !ref.skinned &&
                       !(material.surface.backend() && pass_surface(material)) &&
                       (material.blend != Blend3D::Mask || material.uv_identity());
            };
            for (u32 at = begin; at < end;) {
                if (!ordinary(_local_entries[at])) {
                    LocalEntry entry = _local_entries[at++];
                    scatter(static_cast<u32>(next), entry.count);
                    entry.list_first = static_cast<u32>(next);
                    next += entry.count;
                    _local_batch_entries.push_back(entry);
                    continue;
                }
                const u32 first = at, group_first = static_cast<u32>(_local_batch_entries.size());
                for (; at < end && ordinary(_local_entries[at]); ++at) {
                    const LocalEntry& entry = _local_entries[at];
                    u32& group = _local_batch_slots[_local_batch_refs[entry.ref]];
                    if (group == ~0u) {
                        group = static_cast<u32>(_local_batch_entries.size());
                        auto combined = entry;
                        combined.count = 0;
                        _local_batch_entries.push_back(combined);
                    }
                    _local_batch_destinations[at] = group;
                    _local_batch_entries[group].count += entry.count;
                }
                for (u32 group = group_first; group < _local_batch_entries.size(); ++group) {
                    LocalEntry& entry = _local_batch_entries[group];
                    entry.list_first = static_cast<u32>(next);
                    next += entry.count;
                }
                // list_first is a temporary append cursor, restored once each
                // source span lands directly in its final GPU-list position.
                for (u32 source = first; source < at; ++source) {
                    const LocalEntry& entry = _local_entries[source];
                    LocalEntry& target = _local_batch_entries[_local_batch_destinations[source]];
                    scatter(target.list_first, entry.count);
                    target.list_first += entry.count;
                }
                for (u32 group = group_first; group < _local_batch_entries.size(); ++group) {
                    LocalEntry& entry = _local_batch_entries[group];
                    entry.list_first -= entry.count;
                    _local_batch_slots[_local_batch_refs[entry.ref]] = ~0u;
                }
            }
            view.entry_count = static_cast<u32>(_local_batch_entries.size()) - view.entry_first;
        }
        assert(next == written);
        _local_entries.swap(_local_batch_entries);
    } else if (written) {
        scatter(0, static_cast<u32>(written));
    }
    assert(span_index == _local_spans.size() && available == 0);
    stats.local_gather_cache_bytes = _local_gather_bytes;
    stats.local_copy_bytes = (_local_selection_list.capacity() + _local_list.capacity() + _local_batch_refs.capacity() +
                              _local_batch_slots.capacity() + _local_batch_destinations.capacity()) *
                                 sizeof(u32) +
                             _local_batch_entries.capacity() * sizeof(LocalEntry) +
                             _local_spans.capacity() * sizeof(LocalSpan);
    if (union_count > 0) {
        const u32 instance_bytes = union_count * static_cast<u32>(sizeof(GpuInstance3D));
        // No CPU mirror of the 128-byte GPU records: build each once in disjoint staging ranges.
        const std::function<void(std::span<u8>)> fill_instances = [&](std::span<u8> out) {
            const auto fill = [&](u32 begin, u32 end) {
                for (u32 slot = begin; slot < end; ++slot) {
                    const auto [r, i] = _local_copies[slot];
                    const DrawRef& ref = _refs[r];
                    if (ref.prepared_records) {
                        std::memcpy(out.data() + std::size_t(slot) * sizeof(GpuInstance3D), &ref.prepared_records[i],
                                    sizeof(GpuInstance3D));
                        continue;
                    }
                    GpuInstance3D g{};
                    std::memcpy(g.model, ref.instances[i].transform.m, sizeof(g.model));
                    const Color m = ref.draw->material.color, tint = ref.instances[i].tint;
                    g.color[3] = static_cast<f32>(m.a) / 255.0f * static_cast<f32>(tint.a) / 255.0f;
                    std::memcpy(out.data() + static_cast<std::size_t>(slot) * sizeof(g), &g, sizeof(g));
                }
            };
            if (jobs && union_count >= 4 * local_chunk) {
                jobs->parallel_for(static_cast<i32>((union_count + local_chunk - 1) / local_chunk), [&](i32 b) {
                    const u32 begin = static_cast<u32>(b) * local_chunk;
                    fill(begin, std::min(union_count, begin + local_chunk));
                });
            } else {
                fill(0, union_count);
            }
        };
        bool reused = false;
        if (ctx.prepared) {
            _preparation_rows.resize(union_count);
            for (u32 slot = 0; slot < union_count; ++slot) {
                const auto [r, i] = _local_copies[slot];
                _preparation_rows[slot] = _refs[r].prepared_first + i;
            }
            reused = ctx.prepared->local_upload_generation &&
                     ctx.prepared->local_upload_generation == _local_instance_generation &&
                     ctx.prepared->uploaded_local_rows == _preparation_rows;
            if (!reused && ctx.prepared->upload_generation && ctx.prepared->upload_generation == _instance_generation &&
                ctx.prepared->uploaded_rows == _preparation_rows) {
                // The camera already uploaded this exact union. Both roles can
                // read that buffer; writers detach before replacing its bytes.
                if (_local_instances && _local_instances != _instances &&
                    (!_spare_instances || _spare_instances->size() < _local_instances->size()))
                    _spare_instances = _local_instances;
                _local_instances = _instances;
                ++_local_instance_generation;
                ctx.prepared->local_upload_generation = _local_instance_generation;
                ctx.prepared->uploaded_local_rows.assign(_preparation_rows.begin(), _preparation_rows.end());
                reused = true;
            }
        }
        if (reused) {
            ++stats.shared_uploads;
            stats.shared_instance_bytes += instance_bytes;
        } else {
            if (_local_instances == _instances)
                _local_instances = std::move(_spare_instances);
            ensure_buffer(_local_instances, instance_bytes, min_instance_buffer,
                          SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ |
                              (_gpu_clusters ? SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ : 0u));
            _device->upload_storage_buffer(_local_instances->handle(), 0, instance_bytes, nullptr, true,
                                           &fill_instances);
            ++_local_instance_generation;
            stats.instance_upload_bytes += instance_bytes;
            if (ctx.prepared) {
                auto& prepared = *ctx.prepared;
                prepared.local_upload_generation = _local_instance_generation;
                if (_preparation_rows.capacity() <= prepared.records.size())
                    prepared.uploaded_local_rows.swap(_preparation_rows);
                else
                    prepared.uploaded_local_rows.assign(_preparation_rows.begin(), _preparation_rows.end());
            }
        }
        if (ctx.prepared) {
            stats.preparation_cpu_bytes = ctx.prepared->cpu_bytes();
            stats.preparation_scratch_bytes = _preparation_rows.capacity() * sizeof(u32);
        }
    }
    const u32 list_bytes = static_cast<u32>(_local_list.size() * sizeof(u32));
    ensure_buffer(_local_lists, std::max(list_bytes, 4u), min_caster_list_buffer);
    _device->upload_storage_buffer(_local_lists->handle(), 0, std::max(list_bytes, 4u), _local_list.data(),
                                   /*cycle=*/true);
    if (!_local_cluster_indices.empty()) {
        const u32 index_bytes = static_cast<u32>(_local_cluster_indices.size() * sizeof(u32));
        ensure_buffer(_local_index_buffer, index_bytes, 64 * 1024, SDL_GPU_BUFFERUSAGE_INDEX);
        _device->upload_storage_buffer(_local_index_buffer->handle(), 0, index_bytes, _local_cluster_indices.data(),
                                       /*cycle=*/true);
    }
    if (skinned_in_use && any_skinned) {
        if (!ctx.joints_uploaded) {
            upload_joints(ctx);
        }
        const u32 offset_bytes = union_count * static_cast<u32>(sizeof(u32));
        ensure_buffer(_local_joint_offsets, offset_bytes, min_caster_list_buffer);
        _device->upload_storage_buffer(_local_joint_offsets->handle(), 0, offset_bytes, _local_joint_list.data(),
                                       /*cycle=*/true);
    }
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
    const auto record = [&](SDL_GPURenderPass* pass, const LocalView& view, u32 subset, bool saved) {
        bool recorded = true;
        ShadowUniforms uniforms{commands, view.view_projection, view.clip, view.portal_sun};
        DrawBinder binder{pass};
        for (u32 e = view.entry_first; e < view.entry_first + view.entry_count; ++e) {
            const LocalEntry& entry = _local_entries[e];
            const bool fixed = subset != 0 && _local_static_refs[entry.ref];
            if (subset == 1 && !fixed)
                continue;
            if (subset == 2 && fixed) {
                if (saved) {
                    ++stats.local_shadow_static_skipped_draws;
                    stats.local_shadow_static_skipped_casters += entry.count;
                    stats.local_shadow_static_skipped_triangles +=
                        u64(_refs[entry.ref].mesh->levels.front().index_count / 3) * entry.count;
                }
                continue;
            }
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
        restore = _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                        .fragment = _shadow_restore_shader.handle(),
                                                        .layout = GpuVertexLayout::None,
                                                        .depth_stencil = _shadow_format,
                                                        .depth = GpuDepthTest::Overwrite,
                                                        .depth_only = true});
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
            if (view.packed && !restored) {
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
                static_ready = record(pass, view, 1, false);
                SDL_EndGPURenderPass(pass);
                _local_static_cache[view.cache].valid = static_ready;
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
            if (view.static_cached)
                ++stats.local_shadow_static_cached;
        }
        complete = record(pass, view, static_ready ? 2u : 0u, view.static_cached && static_ready) && complete;
        if (view.portal_sun) {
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
                    {f32(ctx.portal_sun.count), f32(view.size), 0, 0},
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

bool GpuRenderer3D::portal_sun_pass(FrameCtx& ctx) {
    if (!ctx.shadows || ctx.portal_sun.count == 0)
        return true;
    auto original = std::move(_local_views);
    _local_views.clear();
    for (u32 i = 0; i < ctx.portal_sun.count; ++i) {
        const auto& light = ctx.portal_sun.lights[i];
        if (light.aperture[3] < 0)
            continue;
        Mat4f receiver;
        std::memcpy(receiver.m, light.shadow_matrix, sizeof(receiver.m));
        for (u32 source = 0; source < 2; ++source) {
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
    if (!_particle_cast_batches.empty())
        for (const auto& view : _local_views)
            build_particle_cast_view(ctx, view.view_projection, false);
    const u32 maps = ctx.stats.local_shadow_maps, drawn = ctx.stats.local_shadow_drawn;
    build_local_shadows(ctx);
    ctx.stats.local_shadow_maps += maps;
    ctx.stats.local_shadow_drawn += drawn;
    for (u32 i = 0; i + 1 < _local_views.size(); i += 2) {
        auto& receiver = _local_views[i];
        auto& source = _local_views[i + 1];
        if (receiver.cached && source.cached) {
            receiver.drawn = source.drawn = false;
            ctx.stats.local_shadow_drawn -= 2;
            ctx.stats.local_shadow_cached += 2;
        }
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

// The light variants' block for scene `s`, into `slot`. The overlay's lights are carried into its space and have no
// shadows.
void GpuRenderer3D::push_local_lights(const FrameCtx& ctx, u32 s, u32 slot) {
    LocalLightUniforms u = ctx.lu;
    if (s != 0) {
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
    if (!ctx.baked || !ctx.lights_variant || ref.scene != 0)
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
    if (!_baked_fragments[2 * u32(ctx.main_velocity)])
        return BakedVariant::Off;
    // A surface shader reads the bake with its own baked variants (a surface made without them: not at all).
    const auto* surface = dynamic_cast<const GpuSurfaceShader3D*>(m.surface.backend().get());
    if (m.surface.backend() && (!surface || !surface->bakes(ctx.main_velocity))) {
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
        const GpuShader& vertex = ctx.main_velocity     ? _velocity_lightmap_vertex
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
        std::copy_n(ctx.portal_sun.lights.data(), ctx.portal_sun.count, f.portal);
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
    put(f.shadow,
        {static_cast<f32>(std::max(ctx.cascades, 1u)), lights.shadow_receiver_plane_bias ? 1.0f : 0.0f,
         ctx.sun_size > 0 ? 1.0f / static_cast<f32>(ctx.sun_size) : 0.0f},
        0.0f);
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
    }
    // The reflection probes too (prepare_reflections).
    if (s == 0 && ctx.probe_count > 0) {
        f.probes[0] = static_cast<f32>(ctx.probe_count);
        f.probes[1] = static_cast<f32>(_reflection_levels - 1);
        std::memcpy(f.probe, ctx.probe_records.data(), std::size_t(ctx.probe_count) * 24 * sizeof(f32));
    }
    // The probes are in the scene's world: the overlay keeps the sky's light.
    if (ctx.gi_resolved && s == 0) {
        f.gi[0] = 1.0f;
        f.gi[1] = ctx.view->_gi.area_resolved ? 1.0f : 0.0f;
        f.gi[2] = ctx.view->_gi.area_resolved ? static_cast<f32>(ctx.view->_gi.area_emitter_count) : 0.0f;
        f.gi[3] = ctx.scene.global_illumination.probes.intensity;
    }

    SDL_PushGPUFragmentUniformData(ctx.commands, slot, &f, sizeof(f));
}

bool GpuRenderer3D::ssr_trace(FrameCtx& ctx) {
    GpuView3D& view = *ctx.view;
    const Scene3D& scene = ctx.scene;
    const ScreenSpaceReflections3D& settings = scene.ssr;
    const SsrLayout layout = ssr_layout(view._size, view.extent());
    try {
        ensure_buffer(view._ssr_buffer, layout.words * 4, 64,
                      SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_WRITE | SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ |
                          SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: screen-space reflections' buffer not made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        return false;
    }
    // The first frame has no picture to read: nothing this time (the end of the frame keeps one).
    if (!view._ssr_seen || !view._ao_depth || !view._ao_normals)
        return false;
    struct Uniforms {
        f32 view[16], projection[16];
        f32 unproject_xy[4], unproject_zw[4];
        f32 sizes[4], shape[4], colour[4];
    } u{};
    const Mat4f camera_view = scene.camera.view();
    std::memcpy(u.view, camera_view.m, sizeof(u.view));
    std::memcpy(u.projection, ctx.main_projection.m, sizeof(u.projection));
    const Unprojection unproject = unproject_coefficients(ctx.main_projection);
    std::memcpy(u.unproject_xy, unproject.xy, sizeof(u.unproject_xy));
    std::memcpy(u.unproject_zw, unproject.zw, sizeof(u.unproject_zw));
    u.sizes[0] = static_cast<f32>(layout.w);
    u.sizes[1] = static_cast<f32>(layout.h);
    u.sizes[2] = static_cast<f32>(view.extent().x);
    u.sizes[3] = static_cast<f32>(view.extent().y);
    u.shape[0] = std::max(settings.thickness, 1e-3f);
    u.shape[1] = std::max(settings.max_distance, 0.1f);
    u.shape[2] = static_cast<f32>(std::clamp(settings.steps, 8u, 128u));
    u.shape[3] = std::clamp(settings.intensity, 0.0f, 1.0f);
    u.colour[2] = ctx.temporal ? 1.0f : 0.0f;
    SDL_GPUCommandBuffer* commands = ctx.commands;
    const PassMarker marker{commands, _gpu_markers, "kin3d.ssr"};
    const SDL_GPUStorageBufferReadWriteBinding output{.buffer = view._ssr_buffer->handle()};
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, &output, 1);
    if (!pass)
        return false;
    SDL_BindGPUComputePipeline(pass, _ssr_pipeline);
    const std::array<SDL_GPUTextureSamplerBinding, 2> inputs{
        {{view._ao_depth.handle(), _point_sampler}, {view._ao_normals.handle(), _point_sampler}}};
    SDL_BindGPUComputeSamplers(pass, 0, inputs.data(), static_cast<u32>(inputs.size()));
    SDL_PushGPUComputeUniformData(commands, 0, &u, sizeof(u));
    SDL_DispatchGPUCompute(pass, (layout.w + 7) / 8, (layout.h + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    return true;
}

void GpuRenderer3D::ssr_keep_picture(FrameCtx& ctx) {
    GpuView3D& view = *ctx.view;
    if (!view._ssr_buffer || !_ssr_pyramid_pipeline)
        return;
    // The frame's lit picture, linear where there is one: the temporal resolve's, the HDR view's, else the view's own
    // output (sRGB-encoded where the shader encoded it).
    SDL_GPUTexture* source = nullptr;
    bool encoded = false;
    if (ctx.taa && ctx.shown)
        source = ctx.shown->handle();
    else if (view._hdr && view._scene)
        source = view._scene.handle();
    else if (view._resolved) {
        source = view._resolved->texture().handle();
        encoded = view._format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    }
    if (!source)
        return;
    const SsrLayout layout = ssr_layout(view._size, view.extent());
    if (view._ssr_buffer->size() < layout.words * 4)
        return;
    // Level 0 reads the part of the picture this render filled.
    const f32 share_x = static_cast<f32>(view.extent().x) / static_cast<f32>(std::max(view._size.x, 1)),
              share_y = static_cast<f32>(view.extent().y) / static_cast<f32>(std::max(view._size.y, 1));
    SDL_GPUCommandBuffer* commands = ctx.commands;
    const PassMarker marker{commands, _gpu_markers, "kin3d.ssr_picture"};
    // Level 0 from the picture, each level after from the one before: a pass each (each reads the one before's writes).
    u32 w = layout.pw, h = layout.ph, first = layout.pyramid_word, before = first, bw = w, bh = h;
    for (u32 level = 0; level < layout.levels; ++level) {
        const SDL_GPUStorageBufferReadWriteBinding output{.buffer = view._ssr_buffer->handle()};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, nullptr, 0, &output, 1);
        if (!pass)
            return;
        SDL_BindGPUComputePipeline(pass, _ssr_pyramid_pipeline);
        const SDL_GPUTextureSamplerBinding picture{source, _owner->_sampler_linear};
        SDL_BindGPUComputeSamplers(pass, 0, &picture, 1);
        const f32 params[12] = {static_cast<f32>(w),
                                static_cast<f32>(h),
                                static_cast<f32>(bw),
                                static_cast<f32>(bh),
                                static_cast<f32>(first),
                                static_cast<f32>(before),
                                level == 0 ? 1.0f : 0.0f,
                                encoded ? 1.0f : 0.0f,
                                share_x,
                                share_y,
                                view._options.compress && !view._hdr && !ctx.taa ? 1.0f : 0.0f,
                                0.0f};
        SDL_PushGPUComputeUniformData(commands, 0, params, sizeof(params));
        SDL_DispatchGPUCompute(pass, (w + 7) / 8, (h + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
        before = first;
        bw = w;
        bh = h;
        first += w * h * 2;
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    view._ssr_prior = ctx.view_projections[0];
    view._ssr_prior_y = ctx.scene.camera.projection_matrix(ctx.aspect).at(1, 1);
    view._ssr_prior_grid = {static_cast<i32>(layout.pw), static_cast<i32>(layout.ph)};
    view._ssr_prior_levels = layout.levels;
    view._ssr_seen = true;
}

bool GpuRenderer3D::read_environment(const IEnvironmentBackend3D* environment, std::vector<f32>& rgb, Vec2i& size) {
    const auto* own = environment ? dynamic_cast<const GpuEnvironment3D*>(environment) : _sky_env.get();
    if (!own || !own->source)
        return false;
    if (_owner->_frame) {
        _owner->flush_to_frame();
        _owner->_frame->submit();
        _owner->end_frame();
    }
    const u32 w = own->source.width(), h = own->source.height();
    std::vector<u8> texels;
    if (!_device->read_texture_region(own->source, 0, 0, w, h, 8, texels) || texels.size() < std::size_t(w) * h * 8)
        return false;
    rgb.resize(std::size_t(w) * h * 3);
    for (std::size_t i = 0; i < std::size_t(w) * h; ++i)
        for (std::size_t c = 0; c < 3; ++c) {
            u16 half;
            std::memcpy(&half, &texels[i * 8 + c * 2], sizeof(half));
            rgb[i * 3 + c] = from_half(half);
        }
    size = {static_cast<i32>(w), static_cast<i32>(h)};
    return true;
}

bool GpuRenderer3D::read_reflection_capture(IReflectionCaptureBackend3D& base, std::vector<f32>& rgb, Vec2i& size) {
    auto* capture = dynamic_cast<GpuReflectionCapture3D*>(&base);
    if (!capture || !capture->source || capture->captured == 0)
        return false;
    // What is recorded so far (the capture's renders among it) goes to the GPU first, as before a pick's read-back.
    if (_owner->_frame) {
        _owner->flush_to_frame();
        _owner->_frame->submit();
        _owner->end_frame();
    }
    const u32 w = capture->source.width(), h = capture->source.height();
    std::vector<u8> texels;
    if (!_device->read_texture_region(capture->source, 0, 0, w, h, 8, texels) || texels.size() < std::size_t(w) * h * 8)
        return false;
    rgb.resize(std::size_t(w) * h * 3);
    for (std::size_t i = 0; i < std::size_t(w) * h; ++i)
        for (std::size_t c = 0; c < 3; ++c) {
            u16 half;
            std::memcpy(&half, &texels[i * 8 + c * 2], sizeof(half));
            rgb[i * 3 + c] = from_half(half);
        }
    size = {static_cast<i32>(w), static_cast<i32>(h)};
    return true;
}

std::shared_ptr<IReflectionCaptureBackend3D> GpuRenderer3D::create_reflection_capture_from(Vec2i size,
                                                                                           std::span<const f32> rgb) {
    if (!_panorama_pipeline || !_filter_pipeline || !_environment_sampler || !_lights_available)
        return {};
    try {
        const u32 w = static_cast<u32>(size.x), h = static_cast<u32>(size.y);
        auto capture = std::make_shared<GpuReflectionCapture3D>();
        capture->source = reflection_texture(*_device, w, h, 1, GpuDevice::complete_mip_levels(w, h),
                                             SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET |
                                                 SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        std::vector<u16> texels(std::size_t(w) * h * 4);
        for (std::size_t i = 0; i < std::size_t(w) * h; ++i) {
            for (std::size_t c = 0; c < 3; ++c)
                texels[i * 4 + c] = to_half(rgb[i * 3 + c]);
            texels[i * 4 + 3] = to_half(1.0f);
        }
        _device->update_texture(capture->source.handle(), 0, 0, w, h, reinterpret_cast<const u8*>(texels.data()), 8,
                                true);
        _device->generate_mipmaps(capture->source.handle());
        capture->captured = 1; // (as if captured: the renders that use it filter it)
        return capture;
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: reflection capture not loaded",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        return {};
    }
}

void GpuRenderer3D::prepare_reflections(FrameCtx& ctx) {
    ctx.probe_count = 0;
    ctx.reflections = nullptr;
    const Lights3D& lights = ctx.scene.lights;
    if (!_lights_available || !_filter_pipeline || ctx.surface_only)
        return;
    // The probes that reach the view, with a capture made here: by priority, then the nearest; at most the array's.
    struct Chosen {
        const ReflectionProbeSource3D* probe;
        std::shared_ptr<IReflectionCaptureBackend3D> capture;
        f32 distance, volume;
    };
    std::vector<Chosen> chosen;
    const GpuView3D* view = ctx.view;
    const f32 aspect = static_cast<f32>(view->extent().x) / static_cast<f32>(std::max(view->extent().y, 1));
    const GpuFrustum frustum = frustum_of(ctx.scene.camera.view_projection(aspect));
    for (const ReflectionProbeSource3D& probe : lights.reflection_probes) {
        const auto& backend = probe.capture.backend();
        const auto* capture = dynamic_cast<const GpuReflectionCapture3D*>(backend.get());
        if (!capture || capture->captured == 0 || !(probe.intensity > 0.0f) ||
            !(probe.extent.x > 0.0f && probe.extent.y > 0.0f && probe.extent.z > 0.0f))
            continue;
        const Vec3f centre = probe.position + probe.box_offset;
        if (ctx.scene.cull && !sphere_in(frustum, centre, length(probe.extent)))
            continue;
        chosen.push_back({&probe, backend, length(centre - ctx.scene.camera.position),
                          probe.extent.x * probe.extent.y * probe.extent.z});
    }
    std::stable_sort(chosen.begin(), chosen.end(), [](const Chosen& a, const Chosen& b) {
        return a.probe->priority != b.probe->priority ? a.probe->priority > b.probe->priority : a.distance < b.distance;
    });
    if (chosen.size() > max_reflection_probes3d)
        chosen.resize(max_reflection_probes3d);
    // Blended in that order on the GPU: the higher priority, then the smaller box, first.
    std::stable_sort(chosen.begin(), chosen.end(), [](const Chosen& a, const Chosen& b) {
        return a.probe->priority != b.probe->priority ? a.probe->priority > b.probe->priority : a.volume < b.volume;
    });
    if (!ctx.environment && chosen.empty())
        return;
    try {
        // The array: the environment's specular size and levels (256 x 128 without one); made again when they change.
        const u32 w = ctx.environment ? ctx.environment->specular.width() : 256u;
        const u32 levels = ctx.environment ? ctx.environment->levels : 5u;
        if (!_reflections || _reflections.width() != w || _reflection_levels != levels) {
            _reflections =
                reflection_texture(*_device, w, w / 2, 1 + max_reflection_probes3d, levels + 1,
                                   SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
            _reflection_levels = levels;
            _reflection_environment = nullptr;
            _reflection_layers = {};
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: reflection array not made", (LogFields{{.name = "reason", .value = e.what()}}));
        return;
    }
    SDL_GPUCommandBuffer* commands = ctx.commands;
    const u32 w = _reflections.width(), h = _reflections.height();
    // Layer 0: the environment's specular, copied when it was filtered again.
    if (ctx.environment && (_reflection_environment != ctx.environment ||
                            _reflection_environment_generation != ctx.environment->generation)) {
        if (SDL_GPUCopyPass* copy = SDL_BeginGPUCopyPass(commands)) {
            for (u32 level = 0; level < _reflection_levels; ++level) {
                const SDL_GPUTextureLocation from{.texture = ctx.environment->specular.handle(), .mip_level = level};
                const SDL_GPUTextureLocation to{.texture = _reflections.handle(), .mip_level = level};
                SDL_CopyGPUTextureToTexture(copy, &from, &to, std::max(1u, w >> level), std::max(1u, h >> level), 1,
                                            false);
            }
            SDL_EndGPUCopyPass(copy);
            _reflection_environment = ctx.environment;
            _reflection_environment_generation = ctx.environment->generation;
        }
    }
    // A layer each probe: the one its capture is in, else a free one, else the one read longest ago (not this render).
    ++_reflection_renders;
    const auto same = [](const std::weak_ptr<IReflectionCaptureBackend3D>& a,
                         const std::shared_ptr<IReflectionCaptureBackend3D>& b) {
        return !a.owner_before(b) && !b.owner_before(a);
    };
    for (const Chosen& c : chosen) {
        u32 layer = max_reflection_probes3d;
        for (u32 i = 0; i < max_reflection_probes3d && layer == max_reflection_probes3d; ++i)
            if (same(_reflection_layers[i].capture, c.capture) && !_reflection_layers[i].capture.expired())
                layer = i;
        if (layer == max_reflection_probes3d) {
            u64 oldest = ~u64{0};
            for (u32 i = 0; i < max_reflection_probes3d; ++i) {
                const ReflectionLayer& l = _reflection_layers[i];
                const u64 age = l.capture.expired() ? 0 : l.used;
                if (l.used != _reflection_renders && age < oldest) {
                    oldest = age;
                    layer = i;
                }
            }
            _reflection_layers[layer] = {c.capture, 0, 0};
        }
        ReflectionLayer& slot = _reflection_layers[layer];
        slot.used = _reflection_renders;
        const auto& capture = static_cast<const GpuReflectionCapture3D&>(*c.capture);
        if (slot.generation != capture.captured) {
            // Filtered into the array's layer as an environment's levels are, and one level more: what a diffuse
            // surface facing each way receives (over pi), as an environment's irradiance (8 x 4 at the sky's size: it
            // is smooth).
            for (u32 level = 0; level <= _reflection_levels; ++level) {
                const bool diffuse = level == _reflection_levels;
                const SDL_GPUStorageTextureReadWriteBinding output{
                    .texture = _reflections.handle(), .mip_level = level, .layer = 1 + layer};
                SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &output, 1, nullptr, 0);
                if (!pass)
                    return;
                SDL_BindGPUComputePipeline(pass, _filter_pipeline);
                const SDL_GPUTextureSamplerBinding source{capture.source.handle(), _environment_sampler};
                SDL_BindGPUComputeSamplers(pass, 0, &source, 1);
                const u32 lw = std::max(1u, w >> level), lh = std::max(1u, h >> level);
                const f32 roughness =
                    _reflection_levels > 1 ? static_cast<f32>(level) / static_cast<f32>(_reflection_levels - 1) : 0.0f;
                const f32 params[8] = {static_cast<f32>(lw),
                                       static_cast<f32>(lh),
                                       diffuse ? 1.0f : roughness,
                                       diffuse      ? 2.0f
                                       : level == 0 ? 0.0f
                                                    : 1.0f,
                                       static_cast<f32>(capture.source.width()),
                                       static_cast<f32>(capture.source.height()),
                                       static_cast<f32>(diffuse ? irradiance_samples : environment_samples),
                                       0.0f};
                SDL_PushGPUComputeUniformData(commands, 0, params, sizeof(params));
                SDL_DispatchGPUCompute(pass, (lw + 7) / 8, (lh + 7) / 8, 1);
                SDL_EndGPUComputePass(pass);
            }
            slot.generation = capture.captured;
            ++ctx.stats.reflection_filters;
        }
        // Its record (kin_probe_reflection): the boxes' world-to-local rows and centre, the influence box and blend,
        // the parallax box (0: none) and intensity, where it was captured and its layer (negative: it gives no diffuse
        // light, ReflectionProbeSource3D::diffuse).
        const ReflectionProbeSource3D& probe = *c.probe;
        const Vec3f centre = probe.position + probe.box_offset;
        // (the rows of the matrix that turns world into local are where the rotation turns the axes)
        const Vec3f row_x = probe.rotation.rotate({1, 0, 0}), row_y = probe.rotation.rotate({0, 1, 0}),
                    row_z = probe.rotation.rotate({0, 0, 1});
        const Vec3f parallax =
            !probe.parallax ? Vec3f{}
            : (probe.parallax_extent.x > 0.0f && probe.parallax_extent.y > 0.0f && probe.parallax_extent.z > 0.0f)
                ? probe.parallax_extent
                : probe.extent;
        f32* r = ctx.probe_records.data() + std::size_t(ctx.probe_count) * 24;
        put(r, row_x, centre.x);
        put(r + 4, row_y, centre.y);
        put(r + 8, row_z, centre.z);
        put(r + 12, probe.extent, std::max(probe.blend, 0.0f));
        put(r + 16, parallax, probe.intensity);
        put(r + 20, probe.position, static_cast<f32>(1 + layer) * (probe.diffuse ? 1.0f : -1.0f));
        ++ctx.probe_count;
    }
    ctx.reflections = &_reflections;
    if (ctx.probe_count > 0)
        ctx.lights_variant = true;
    ctx.stats.reflection_probes = ctx.probe_count;
}

void GpuRenderer3D::sky_environment(FrameCtx& ctx) {
    const Scene3D& scene = ctx.scene;
    RenderDebugStats3D& stats = ctx.stats;
    const Sky3D& sky = scene.sky;
    stats.sky_env_generations = _sky_env_generations;
    if (!scene.lights.sky_lights_scene || sky.mode != SkyMode3D::Procedural || !_sky_env_shader || !_filter_pipeline ||
        !_environment_sampler) {
        return;
    }
    // What the panorama is a function of: the sun and moon, the haze, the intensities and the colours. It is made again
    // when any of them has moved by more than the threshold, and not sooner than `light_interval` renders after the
    // last time.
    AtmosphereUniforms atmosphere{};
    fill_atmosphere(atmosphere, sky, scene.lights.sun.direction);
    std::array<f32, 16> key{};
    std::size_t k = 0;
    for (const f32* part : {atmosphere.sun, atmosphere.moon}) {
        for (int i = 0; i < 3; ++i) {
            key[k++] = part[i];
        }
    }
    key[k++] = atmosphere.sun[3];
    key[k++] = atmosphere.shape[0];
    key[k++] = atmosphere.shape[2];
    key[k++] = atmosphere.shape[3];
    for (const f32* part : {atmosphere.ground, atmosphere.night}) {
        for (int i = 0; i < 3 && k < key.size(); ++i) {
            key[k++] = part[i];
        }
    }
    f32 moved = 0.0f;
    for (std::size_t i = 0; i < key.size(); ++i) {
        // Relative to a light of 1 and above: the sun's intensity of 3 moving by a hundredth is a third of a percent.
        moved = std::max(moved, std::abs(key[i] - _sky_key[i]) / std::max(1.0f, std::abs(_sky_key[i])));
    }
    // The clouds in it (Scene3D::clouds): what they are made of, how far the wind has taken them and where the camera
    // is, in shares of their shapes' tile and of a kilometre: a drift of a fraction of a percent of a tile makes it
    // again (every few seconds at the default wind), not every frame.
    const Clouds3D& clouds = scene.clouds;
    const bool with_clouds =
        _clouds_env_shader && _clouds_trace_pipeline && _cloud_noise_pipeline && clouds_possible(clouds, scene.camera);
    std::array<f32, 12> cloud_key{};
    if (with_clouds) {
        const f32 tile = 1.0f / std::max(clouds.shape_scale, 1.0f);
        const Vec3f drift = clouds.wind * scene.time;
        const Vec3f eye = scene.camera.position;
        cloud_key = {1.0f,
                     clouds.coverage,
                     clouds.kind,
                     clouds.bottom * 0.001f,
                     clouds.top * 0.001f,
                     clouds.density * 10.0f,
                     clouds.erosion,
                     drift.x * tile,
                     drift.z * tile,
                     eye.x * tile,
                     eye.z * tile,
                     eye.y * 0.001f};
    }
    for (std::size_t i = 0; i < cloud_key.size(); ++i) {
        moved = std::max(moved, std::abs(cloud_key[i] - _sky_env_clouds[i]));
    }
    // (Another coverage map: made again.)
    const void* weather = with_clouds ? clouds.weather_map.backend().get() : nullptr;
    if (weather != _sky_env_weather) {
        moved = std::max(moved, 1.0f);
    }
    const bool have = _sky_env && _sky_env->filtered;
    const bool changed = !have || moved > sky.light_threshold;
    if (have && (!changed || _sky_env_age < sky.light_interval)) {
        ++_sky_env_age;
        ctx.environment = _sky_env.get();
        ctx.sky_env_used = true;
        return;
    }
    const auto started = std::chrono::steady_clock::now();
    try {
        if (!_sky_env) {
            _sky_env = allocate_environment(sky_env_width, sky_env_height);
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the sky's environment not made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        return;
    }
    SDL_GPUCommandBuffer* commands = ctx.commands;
    // The clouds' noise first (a compute pass: not inside the panorama's).
    const bool draw_clouds = with_clouds && make_cloud_noise(commands, stats);
    SDL_GPUColorTargetInfo target{};
    target.texture = _sky_env->source.handle();
    target.load_op = SDL_GPU_LOADOP_DONT_CARE; // all of it is written
    target.store_op = SDL_GPU_STOREOP_STORE;
    target.cycle = true;
    SDL_GPUGraphicsPipeline* p = fullscreen(_sky_env_shader.handle(), SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    if (!p) {
        return;
    }
    if (SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(commands, &target, 1, nullptr)) {
        set_viewport(pass, sky_env_width, sky_env_height);
        SDL_BindGPUGraphicsPipeline(pass, p);
        SkyEnvUniforms u{};
        put(u.target, {static_cast<f32>(sky_env_width), static_cast<f32>(sky_env_height), 0.0f}, 0.0f);
        u.atmosphere = atmosphere;
        SDL_PushGPUFragmentUniformData(commands, 0, &u, sizeof(u));
        SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
        // The clouds over it, as the view sees them from the camera (without the fog: the panorama has none).
        SDL_GPUGraphicsPipeline* over =
            draw_clouds ? _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                                .fragment = _clouds_env_shader.handle(),
                                                                .blend = GpuBlendMode::Premultiplied,
                                                                .format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                                                .layout = GpuVertexLayout::None})
                        : nullptr;
        if (over) {
            make_cloud_params(ctx);
            CloudEnvUniforms cu{};
            put(cu.eye, scene.camera.position, 0.0f);
            put(cu.target, {static_cast<f32>(sky_env_width), static_cast<f32>(sky_env_height), 0.0f}, 0.0f);
            cu.clouds = ctx.cloud_params;
            cu.clouds.sun_light[3] = 0.0f;
            cu.atmosphere = ctx.cloud_atmosphere;
            const std::array<SDL_GPUTextureSamplerBinding, 3> noise{
                SDL_GPUTextureSamplerBinding{_cloud_shape.handle(), _cloud_sampler},
                SDL_GPUTextureSamplerBinding{_cloud_detail.handle(), _cloud_sampler},
                SDL_GPUTextureSamplerBinding{cloud_weather(ctx.scene), _cloud_sampler}};
            SDL_BindGPUGraphicsPipeline(pass, over);
            SDL_BindGPUFragmentSamplers(pass, 0, noise.data(), static_cast<u32>(noise.size()));
            SDL_PushGPUFragmentUniformData(commands, 0, &cu, sizeof(cu));
            SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
            stats.clouds_in_sky_light = true;
        }
        SDL_EndGPURenderPass(pass);
    }
    SDL_GenerateMipmapsForGPUTexture(commands, _sky_env->source.handle());
    filter_environment(commands, *_sky_env);
    _sky_key = key;
    _sky_env_clouds = cloud_key;
    _sky_env_weather = weather;
    _sky_env_age = 0;
    ++_sky_env_generations;
    stats.sky_env_generations = _sky_env_generations;
    stats.sky_env_regenerated = true;
    stats.sky_env_cpu_ms = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - started).count();
    ctx.environment = _sky_env.get();
    ctx.sky_env_used = true;
}

// The sky triangle into `pass`, which is at the scene's viewport: mode 0 the colour, 1 the colour and the velocity (the
// main pass of temporal anti-aliasing with no pre-pass), 2 the velocity alone (into the pre-pass's, over its depth).
void GpuRenderer3D::draw_sky(FrameCtx& ctx, SDL_GPURenderPass* pass, u32 mode) {
    const GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    const Sky3D& sky = scene.sky;
    SDL_GPUGraphicsPipeline* p =
        mode == 2 ? sky_velocity_pipeline(_ao_depth_format)
                  : sky_pipeline(ctx.taa ? hdr_format : view->_format, ctx.taa ? 1u : view->_samples, mode == 1);
    if (!p) {
        return;
    }
    const bool orthographic = scene.camera.projection == Projection3D::Orthographic;
    SkyUniforms u{};
    // Where each pixel looks: the jittered view-projection (the meshes are drawn with it, and the sky's samples must be
    // where theirs are, or the edge between them would crawl under temporal anti-aliasing), unprojected at the near
    // plane.
    std::memcpy(u.inverse_view_projection, ctx.drawn[0].inverse().m, sizeof(u.inverse_view_projection));
    std::memcpy(u.view_projection, ctx.view_projections[0].m, sizeof(u.view_projection));
    std::memcpy(u.prior_view_projection, (ctx.taa_reset || !ctx.taa ? ctx.view_projections : view->_taa_prior)[0].m,
                sizeof(u.prior_view_projection));
    const bool panorama = sky.mode == SkyMode3D::Image && ctx.environment;
    put(u.target, {static_cast<f32>(view->extent().x), static_cast<f32>(view->extent().y), panorama ? 1.0f : 0.0f},
        orthographic ? 1.0f : 0.0f);
    put(u.camera, scene.camera.position, 1.0f);
    put(u.forward, scene.camera.forward(), 0.0f);
    constexpr f32 degrees_to_radians = 3.14159265f / 180.0f;
    put(u.disc,
        {std::max(sky.sun_size, 0.01f) * 0.5f * degrees_to_radians,
         std::max(sky.moon_size, 0.01f) * 0.5f * degrees_to_radians, sky.sun_disc},
        sky.stars ? sky.star_brightness : 0.0f);
    const bool moon = sky.moon && sky.moon_light > 0.0f;
    put_color(u.moon_color, sky.moon_color * (sky.moon_light * moon_disc_gain), moon ? 1.0f : 0.0f);
    fill_atmosphere(u.atmosphere, sky, scene.lights.sun.direction);
    if (ctx.fog) {
        fill_fog(u.fog, ctx.fog_look, sky, orthographic);
        u.fog.view[2] = ctx.fog_sun || ctx.fog_volume_sun ? 1.0f : 0.0f;
    }
    if (mode != 2) {
        const SDL_GPUTextureSamplerBinding environment =
            ctx.environment && panorama
                ? SDL_GPUTextureSamplerBinding{ctx.environment->specular.handle(), _environment_sampler}
                : SDL_GPUTextureSamplerBinding{_owner->_white.handle(), _owner->_sampler_linear};
        SDL_BindGPUGraphicsPipeline(pass, p);
        SDL_BindGPUFragmentSamplers(pass, 0, &environment, 1);
        SDL_PushGPUFragmentUniformData(ctx.commands, 1, &u, sizeof(u));
    } else {
        SDL_BindGPUGraphicsPipeline(pass, p);
        SDL_PushGPUFragmentUniformData(ctx.commands, 0, &u, sizeof(u));
    }
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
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

bool GpuRenderer3D::shadow_pass(FrameCtx& ctx) {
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

// The shadow cache (Lights3D::cache_shadows). The pass is a function of: the map, the cascades' views, the camera (it
// decides which casters reach the view, and the cascades' fit), the levels of detail, and each caster's mesh, material
// and copies. Everything but the copies is written into `key` (bytes, compared exactly); the copies, which are most of
// the data, are compared against a snapshot taken only after two renders agreed on the key and on a sample of them, so
// that a scene that moves costs a small key and the sample.
// The same ordered byte spans are compared on a cache hit and copied after a
// draw. Keep instance records followed by each posed copy's joint matrices.
template <class Consume> bool GpuRenderer3D::visit_shadow_copy_bytes(Consume&& consume) const {
    for (const DrawRef& ref : _refs) {
        if (!ref.caster)
            continue;
        if (!consume(ref.instances, static_cast<std::size_t>(ref.draw->count) * sizeof(MeshInstance3D)))
            return false;
        if (ref.skinned) {
            const std::size_t pose_bytes = ref.mesh->skin_bounds.size() * sizeof(Mat4f);
            for (u32 i = 0; i < ref.draw->count; ++i)
                if (!consume(ref.joints + ref.skin_first[i], pose_bytes))
                    return false;
        }
    }
    return true;
}

bool GpuRenderer3D::shadow_unchanged(FrameCtx& ctx) {
    ShadowCache& c = _shadow_cache;
    c.eligible = false;
    if (!ctx.scene.lights.cache_shadows && !ctx.shadow_history) {
        c.valid = false;
        c.prev_key.clear();
        return false;
    }
    std::vector<u8>& key = c.scratch;
    key.clear();
    CacheBytes payload{key};
    const Lights3D& lights = ctx.scene.lights;
    const Lod3D& lod = ctx.scene.lod;
    payload.value(_shadow_generation);
    const u32 maps = ctx.cascades > 1 ? ctx.cascades : 1;
    for (u32 i = 0; i < maps; ++i) {
        const auto* particles =
            particle_cast_view(ctx.cascades > 1 ? ctx.plan.cascade[i].view_projection : ctx.light_vp);
        if (particles && particles->unstable) {
            c.valid = false;
            c.prev_key.clear();
            return false;
        }
        payload.value(particles ? particles->key : u64{0});
    }
    payload.value(_shadow_size);
    payload.value(_shadow_layers);
    payload.value(ctx.cascades);
    payload.value(ctx.sun_shared);
    if (!ctx.sun_shared)
        payload.value(ctx.view->_size);
    payload.value(ctx.scene.cull);
    payload.value(ctx.gpu_clusters);
    payload.value(_gc.active);
    payload.value(lights.sun.direction);
    payload.value(lights.shadow_area);
    payload.value(lod.enabled);
    payload.value(lod.error_pixels);
    payload.value(lod.bias);
    payload.value(ctx.scene.debug.force_level);
    payload.value(ctx.scene.debug.gpu_culling);
    payload.value(lod.max_cluster_triangles);
    const LodView& lv = ctx.lod[0];
    payload.value(lv.on);
    payload.value(lv.force);
    payload.value(lv.orthographic);
    payload.value(lv.pixels);
    payload.value(lv.per_unit);
    // Mesh caster reach/LOD and cascade fitting depend on the camera. A
    // particle-only fixed map instead depends on its selected quad keys.
    // (A shared map, ctx.sun_shared: the camera decides nothing of it.)
    if (!ctx.sun_shared &&
        (ctx.cascades > 1 || std::any_of(_refs.begin(), _refs.end(), [](const auto& ref) { return ref.caster; }))) {
        payload.value(lv.eye);
        payload.value(lv.forward);
        payload.matrix(ctx.view_projections[0]);
        payload.frustum(ctx.frustums[0]);
    }
    payload.matrix(ctx.light_vp);
    payload.frustum(ctx.light_frustum);
    if (ctx.cascades > 1) {
        for (u32 k = 0; k < ctx.cascades; ++k) {
            payload.matrix(ctx.plan.cascade[k].view_projection);
            payload.frustum(ctx.cascade_frustums[k]);
            payload.frustum(ctx.slice_frustums[k]);
        }
    }
    // Most renders of a cached map change nothing: the same head, revisions and watched casters say so at once.
    c.head = key.size();
    c.after_head_only = c.head_only;
    c.head_only = false;
    if (ctx.scene.lights.cache_shadows && shadow_fast_hit(ctx))
        return true;
    // A camera or map that changed since the last render (one that moves, or views taking turns): no map to find, and
    // none to keep (the key must hold still over two renders first), so the casters' part of it is not made. The next
    // render compares its head with this one.
    if (!c.valid && (c.prev_key.size() < c.head || std::memcmp(c.prev_key.data(), key.data(), c.head) != 0)) {
        c.prev_key.assign(key.begin(), key.end());
        c.prev_sample = 0;
        c.head_only = true;
        return false;
    }
    u64 sample = 0x9E3779B97F4A7C15ull;
    const auto mix = [&](u64 w) {
        sample = ((sample ^ w) * 0xFF51AFD7ED558CCDull);
        sample ^= sample >> 29;
    };
    for (const DrawRef& ref : _refs) {
        if (!ref.caster) {
            continue;
        }
        const Material3D& m = ref.draw->material;
        const auto* texture = dynamic_cast<const GpuTextureBackend*>(m.texture.backend().get());
        if (m.blend == Blend3D::Mask && texture && texture->premultiplied()) {
            c.valid = false; // a render target: drawn into without a trace
            c.prev_key.clear();
            return false;
        }
        payload.value(ref.mesh->serial);  // a skinned mesh's skeleton is the mesh's (its skin, and so its joint count),
                                          // so this is its identity
        payload.value(ref.mesh->content); // and its shape (morph targets)
        payload.value(ref.draw->count);
        payload.value(ref.levels);
        payload.value(ref.clustered);
        payload.value(ref.skinned);
        payload.value(ref.skinned ? ref.mesh->skin_bounds.size() : std::size_t{0});
        payload.value(m.double_sided);
        payload.value(m.blend);
        if (const auto* surface = shadow_surface(m, ref.skinned);
            surface && !surface_key(payload, m, surface, shadow_time(ctx.scene, m), _offset_eye, _offset_forward,
                                    surface_maps(m))) {
            c.valid = false; // one of its maps is a render target: drawn into without a trace
            c.prev_key.clear();
            return false;
        }
        if (m.blend == Blend3D::Mask) {
            cutout_key(payload, m);
            shadow_sampler_key(payload, m, texture, _anisotropy, _lod_bias);
            payload.value(texture);
            payload.value(texture ? texture->version() : u64{0});
        }
        // A sample of the copies: up to eight, spread over the draw, and its ends.
        const u32 n = ref.draw->count;
        const u32 step = std::max(1u, n / 8);
        const auto mix_instance = [&](const MeshInstance3D& instance) {
            for (std::size_t w = 0; w < sizeof(MeshInstance3D) / 8; ++w) {
                u64 word;
                std::memcpy(&word, reinterpret_cast<const u8*>(&instance) + w * 8, 8);
                mix(word);
            }
        };
        // A posed copy's pose is in the sample as well (the matrices are what moves the shadow, the copy's own placing
        // is the same).
        const auto mix_pose = [&](u32 i) {
            if (!ref.skinned) {
                return;
            }
            const std::span<const Mat4f> pose{ref.joints + ref.skin_first[i], ref.mesh->skin_bounds.size()};
            for (const Mat4f& m : pose) {
                for (std::size_t w = 0; w < sizeof(Mat4f) / 8; ++w) {
                    u64 word;
                    std::memcpy(&word, reinterpret_cast<const u8*>(&m) + w * 8, 8);
                    mix(word);
                }
            }
        };
        for (u32 i = 0; i < n; i += step) {
            mix_instance(ref.instances[i]);
            mix_pose(i);
        }
        mix_instance(ref.instances[n - 1]);
        mix_pose(n - 1);
    }
    static_assert(sizeof(MeshInstance3D) % 8 == 0, "the sample reads whole words of a MeshInstance3D");
    for (std::size_t i = 0; i + 8 <= key.size(); i += 8) {
        u64 w;
        std::memcpy(&w, key.data() + i, 8);
        mix(w);
    }
    mix(key.size());
    c.eligible = true;
    c.now = sample;
    if (c.valid && c.sample == sample && c.key == key) {
        // The copies, in full: stops at the first that differs.
        std::size_t at = 0;
        const bool same = visit_shadow_copy_bytes([&](const void* data, std::size_t bytes) {
            if (at + bytes > c.copies.size() || std::memcmp(data, c.copies.data() + at, bytes) != 0)
                return false;
            at += bytes;
            return true;
        });
        if (same && at == c.copies.size()) {
            shadow_fast_record(ctx);
            return ctx.scene.lights.cache_shadows;
        }
        c.valid = false;
        c.backoff =
            8; // the sample agreed and the copies did not: a scene that moves a little; do not copy it every render
    }
    return false;
}

void GpuRenderer3D::shadow_drawn(FrameCtx& ctx, bool complete) {
    ShadowCache& c = _shadow_cache;
    if (complete) {
        if (ctx.shadow_history && c.eligible) {
            u64 content = 1469598103934665603ull;
            taa_hash(content, c.scratch.data(), c.scratch.size());
            visit_shadow_copy_bytes([&](const void* bytes, std::size_t size) {
                taa_hash(content, bytes, size);
                return true;
            });
            _shadow_revision = content;
        } else {
            ++_shadow_revision; // invalidate future TAA readers without hashing unused content
        }
    }
    if (!ctx.scene.lights.cache_shadows) {
        c.valid = false;
        c.prev_key.clear();
        return;
    }
    if (!c.eligible || !complete) {
        c.valid = false;
        if (!c.head_only || !complete) { // (a head kept to compare the next render's with)
            c.prev_key.clear();
            c.prev_sample = 0;
        }
        return;
    }
    // Two renders agreed on the key; or the last one stopped at a head this one has (a camera that came to rest): what
    // is copied is this render's, so either is safe, and the second keeps the cache as quick to warm as before.
    const bool still = (!c.prev_key.empty() && c.prev_sample == c.now && c.prev_key == c.scratch) ||
                       (c.after_head_only && c.prev_key.size() == c.head && c.head <= c.scratch.size() &&
                        std::memcmp(c.prev_key.data(), c.scratch.data(), c.head) == 0);
    if (still && c.backoff == 0) {
        c.copies.clear();
        CacheBytes payload{c.copies};
        visit_shadow_copy_bytes([&](const void* data, std::size_t bytes) {
            payload.append(data, bytes);
            return true;
        });
        c.key = c.scratch;
        c.sample = c.now;
        c.valid = true;
        shadow_fast_record(ctx);
    } else {
        c.valid = false;
        c.backoff -= c.backoff > 0 ? 1u : 0u;
    }
    c.prev_key = c.scratch;
    c.prev_sample = c.now;
}

// The scenes' identities and revisions (their draws, copies, materials and poses) and every mesh's shape: false for a
// scene whose copies may be edited without its knowing (add_instances).
bool GpuRenderer3D::shadow_revisions(const FrameCtx& ctx, std::vector<u64>& out) const {
    out.clear();
    for (const Scene3D* s : ctx.scenes) {
        if (!s) {
            out.push_back(0);
            continue;
        }
        if (s->instances_exposed())
            return false;
        out.insert(out.end(), {s->draw_identity(), s->draw_revision(), s->pose_revision()});
    }
    out.push_back(_mesh_contents);
    return true;
}

// A caster's part of the key that changes with none of shadow_revisions': a batch's copies, a cut-out's picture, a
// surface's time and maps. False if it cannot be watched (as shadow_unchanged gives up on it).
bool GpuRenderer3D::shadow_watched(const FrameCtx& ctx, const DrawRef& ref, std::vector<u8>& out) {
    CacheBytes payload{out};
    const Material3D& m = ref.draw->material;
    if (ref.draw->batch) {
        payload.value(ref.draw->batch.identity());
        payload.value(ref.draw->batch.revision());
    }
    if (m.blend == Blend3D::Mask) {
        const auto* texture = dynamic_cast<const GpuTextureBackend*>(m.texture.backend().get());
        payload.value(texture);
        payload.value(texture ? texture->version() : u64{0});
    }
    if (const auto* surface = shadow_surface(m, ref.skinned))
        return surface_key(payload, m, surface, shadow_time(ctx.scene, m), _offset_eye, _offset_forward,
                           surface_maps(m));
    return true;
}

// After the cache was found (or made) valid the slow way: what shadow_fast_hit compares from then on.
void GpuRenderer3D::shadow_fast_record(const FrameCtx& ctx) {
    ShadowCache& c = _shadow_cache;
    c.fast = c.head <= c.scratch.size() && shadow_revisions(ctx, c.fast_revisions);
    if (!c.fast)
        return;
    c.fast_head.assign(c.scratch.begin(), c.scratch.begin() + static_cast<std::ptrdiff_t>(c.head));
    c.fast_refs = _refs.size();
    c.watch.clear();
    c.watched.clear();
    for (u32 r = 0; r < _refs.size(); ++r) {
        const DrawRef& ref = _refs[r];
        if (!ref.caster)
            continue;
        const Material3D& m = ref.draw->material;
        if (!ref.draw->batch && m.blend != Blend3D::Mask && !shadow_surface(m, ref.skinned))
            continue;
        c.watch.emplace_back(r, ref.draw);
        if (!shadow_watched(ctx, ref, c.watched)) {
            c.fast = false;
            return;
        }
    }
}

// The same scenes at the same revisions, seen from the same place into the same maps, and the watched casters as they
// were: the same casters and copies, so the maps are what this render would draw.
bool GpuRenderer3D::shadow_fast_hit(const FrameCtx& ctx) {
    ShadowCache& c = _shadow_cache;
    if (!c.valid || !c.fast || _refs.size() != c.fast_refs || c.head != c.fast_head.size() ||
        std::memcmp(c.scratch.data(), c.fast_head.data(), c.head) != 0)
        return false;
    if (!shadow_revisions(ctx, c.revisions_now) || c.revisions_now != c.fast_revisions)
        return false;
    c.watched_now.clear();
    for (const auto& [r, draw] : c.watch) {
        const DrawRef& ref = _refs[r];
        if (ref.draw != draw || !ref.caster || !shadow_watched(ctx, ref, c.watched_now))
            return false;
    }
    return c.watched_now == c.watched;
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
    // Both of them, at one size (the occlusion not at half): one blur serves both.
    const bool merge = ao.enabled && want_contact && _ao_blur_both_pipeline &&
                       view->_ao_raw.width() == view->_contact_raw.width() &&
                       view->_ao_raw.height() == view->_contact_raw.height();
    _chain_ready = false;
    if (ao.enabled) {
        f32 detail_reach = ao.radius;
        if (ctx.gi_lit) {
            const auto& gi = (_gi_borrowed ? _gi_borrowed : view)->_gi;
            // GI samples 0.3 spacings out from the receiver. Keep full-weight AO for geometry beneath that
            // offset (at least a finest voxel); select it per surface using resolved GI coverage.
            detail_reach = std::max(gi.cell, gi_normal_bias * gi.cell * static_cast<f32>(gi.spacing));
        }
        compute_occlusion(commands, *view, scene.camera, ctx.main_projection, ao, detail_reach, stats, !merge);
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
    ctx.occluded = ao.enabled && stats.ao_dispatches > 0;
    ctx.contacted = want_contact && stats.contact_dispatches > 0;
    ctx.cloud_shadowed = ctx.cloud_map && cloud_shadow_screen(ctx);
    ctx.gi_resolved = ctx.gi_lit && gi_resolve(commands, *view, _gi_borrowed, scene, ctx.main_projection,
                                               ctx.temporal && !ctx.taa_reset, stats);
    // (A view borrowing another's GI has no area lights' light: theirs is that view's, on its own pixels.)
    view->_gi.area_resolved =
        !_gi_borrowed && ctx.gi_resolved && gi_area(commands, *view, scene, ctx.main_projection, stats);
    // (Added to a float picture after the main pass: an HDR view's or temporal anti-aliasing's.)
    ctx.fog_sun = ctx.fog_sun_wanted && ctx.fog && (view->_hdr || ctx.taa) && fog_sun(commands, *view, ctx, stats);
    ctx.fog_volume =
        ctx.fog_volume_wanted && ctx.fog && (view->_hdr || ctx.taa) && fog_volume(commands, *view, ctx, stats);
    ctx.ssr = ctx.ssr_wanted && ssr_trace(ctx);
    stats.ssr_traces = ctx.ssr ? 1 : 0;
    if (ctx.ssr)
        ctx.lights_variant = true;
}

bool GpuRenderer3D::fog_sun(SDL_GPUCommandBuffer* commands, GpuView3D& view, FrameCtx& ctx, RenderDebugStats3D& stats) {
    if (!_fog_sun_pipeline || !_fog_sun_apply_shader || !ctx.shadows || !view._ao_depth || !_point_sampler) {
        return false;
    }
    const u32 hw = std::max(1u, (static_cast<u32>(view._size.x) + 1) / 2),
              hh = std::max(1u, (static_cast<u32>(view._size.y) + 1) / 2);
    try {
        if (!view._fog_sun || view._fog_sun.width() != hw || view._fog_sun.height() != hh) {
            view._fog_sun =
                _device->create_target(hw, hh, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                       SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the fog's sunlit share could not be made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        view._fog_sun = {};
        return false;
    }
    const Scene3D& scene = ctx.scene;
    const Lights3D& lights = scene.lights;
    const Camera3D& camera = scene.camera;
    FogSunUniforms u{};
    std::memcpy(u.to_world, camera.view().inverse().m, sizeof(u.to_world));
    // The inverse of the projection the pre-pass drew with, as gtao.comp reads it.
    const Mat4f inverse = ctx.main_projection.inverse();
    const f32 xy[4] = {inverse.at(0, 0), inverse.at(1, 1), inverse.at(0, 3), inverse.at(1, 3)};
    const f32 zw[4] = {inverse.at(2, 2), inverse.at(2, 3), inverse.at(3, 2), inverse.at(3, 3)};
    std::memcpy(u.unproject_xy, xy, sizeof(xy));
    std::memcpy(u.unproject_zw, zw, sizeof(zw));
    put(u.sizes, {static_cast<f32>(hw), static_cast<f32>(hh), static_cast<f32>(view._ao_depth.width())},
        static_cast<f32>(view._ao_depth.height()));
    put(u.eye, camera.position, 0.0f);
    put(u.forward, camera.forward(), std::clamp(lights.sun_shadow_strength, 0.0f, 1.0f));
    fill_fog(u.fog, scene.fog, scene.sky, false);
    // The cascades as the main pass has them; one map is cascade 0 over the whole area.
    u32 count = 1;
    f32 reach = lights.shadow_distance > 0.0f ? lights.shadow_distance : 100.0f;
    if (ctx.cascades > 1) {
        count = ctx.cascades;
        for (u32 k = 0; k < count; ++k) {
            const ShadowCascade3D& c = ctx.plan.cascade[k];
            std::memcpy(u.shadow_matrix + 16 * k, c.view_projection.m, 16 * sizeof(f32));
            u.cascade_end[k] = c.slice_far;
            u.cascade_bias[k] = std::max(lights.shadow_bias, 0.0f) * c.texel_world / c.depth_range;
        }
        reach = ctx.plan.cascade[count - 1].slice_far;
    } else {
        std::memcpy(u.shadow_matrix, ctx.light_vp.m, 16 * sizeof(f32));
        u.cascade_bias[0] = std::max(lights.shadow_bias, 0.0f) * ctx.texel_world / ctx.depth_range;
    }
    // Each frame's walk offset by the golden ratio under temporal anti-aliasing (which averages them), else fixed.
    const f32 offset = ctx.temporal ? std::fmod(static_cast<f32>(view._taa_frame) * 0.618034f, 1.0f) : 0.0f;
    put(u.shadow, {static_cast<f32>(count), reach, offset}, static_cast<f32>(fog_sun_steps));
    put(u.sun, normalize(lights.sun.direction), 0.0f);
    put_color(u.sun_light, lights.sun.color, 0.0f);
    if (ctx.cloud_map) {
        std::memcpy(u.cloud_map, ctx.cloud_map_at, sizeof(u.cloud_map));
        std::memcpy(u.cloud_toward, ctx.cloud_toward, sizeof(u.cloud_toward));
    }
    ctx.fog_sun_uniforms = u;
    const SDL_GPUStorageTextureReadWriteBinding out{.texture = view._fog_sun.handle(), .cycle = true};
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &out, 1, nullptr, 0);
    if (!pass) {
        return false;
    }
    const std::array<SDL_GPUTextureSamplerBinding, 3> samplers{
        SDL_GPUTextureSamplerBinding{view._ao_depth.handle(), _point_sampler},
        SDL_GPUTextureSamplerBinding{_shadow_map.handle(), _compare_sampler},
        SDL_GPUTextureSamplerBinding{ctx.cloud_map ? view._cloud_shadow.handle() : _owner->_white.handle(),
                                     _owner->_sampler_linear}};
    SDL_BindGPUComputePipeline(pass, _fog_sun_pipeline);
    SDL_BindGPUComputeSamplers(pass, 0, samplers.data(), static_cast<u32>(samplers.size()));
    SDL_PushGPUComputeUniformData(commands, 0, &u, sizeof(u));
    SDL_DispatchGPUCompute(pass, (hw + 7) / 8, (hh + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    stats.fog_sun_shadowed = true;
    return true;
}

void GpuRenderer3D::fog_sun_apply(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    // The picture the main pass drew (a float one: see fog_sun's caller), resolved from its samples.
    SDL_GPUTexture* picture = view->_hdr ? view->_scene.handle() : ctx.taa ? view->_taa_in.handle() : nullptr;
    SDL_GPUGraphicsPipeline* p = fullscreen_additive(_fog_sun_apply_shader.handle(), hdr_format);
    if (!picture || !p) {
        return;
    }
    SDL_GPUColorTargetInfo target{};
    target.texture = picture;
    target.load_op = SDL_GPU_LOADOP_LOAD;
    target.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(ctx.commands, &target, 1, nullptr);
    if (!pass) {
        return;
    }
    set_viewport(pass, view->_size.x, view->_size.y);
    SDL_BindGPUGraphicsPipeline(pass, p);
    const std::array<SDL_GPUTextureSamplerBinding, 2> samplers{
        SDL_GPUTextureSamplerBinding{view->_ao_depth.handle(), _point_sampler},
        SDL_GPUTextureSamplerBinding{view->_fog_sun.handle(), _owner->_sampler_linear}};
    SDL_BindGPUFragmentSamplers(pass, 0, samplers.data(), 2);
    SDL_PushGPUFragmentUniformData(ctx.commands, 0, &ctx.fog_sun_uniforms, sizeof(ctx.fog_sun_uniforms));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

bool GpuRenderer3D::fog_sun_apply(FrameCtx& ctx, SDL_GPURenderPass* pass, SDL_GPUTextureFormat depth_format,
                                  SDL_GPUTextureFormat format, u32 samples) {
    SDL_GPUGraphicsPipeline* p = _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                                       .fragment = _fog_sun_apply_shader.handle(),
                                                                       .blend = GpuBlendMode::PremultipliedAdditive,
                                                                       .format = format,
                                                                       .layout = GpuVertexLayout::None,
                                                                       .depth_stencil = depth_format,
                                                                       .samples = sample_count(samples)});
    if (!p)
        return false;
    SDL_BindGPUGraphicsPipeline(pass, p);
    const std::array<SDL_GPUTextureSamplerBinding, 2> samplers{
        SDL_GPUTextureSamplerBinding{ctx.view->_ao_depth.handle(), _point_sampler},
        SDL_GPUTextureSamplerBinding{ctx.view->_fog_sun.handle(), _owner->_sampler_linear}};
    SDL_BindGPUFragmentSamplers(pass, 0, samplers.data(), 2);
    SDL_PushGPUFragmentUniformData(ctx.commands, 0, &ctx.fog_sun_uniforms, sizeof(ctx.fog_sun_uniforms));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    return true;
}

bool GpuRenderer3D::fog_volume(SDL_GPUCommandBuffer* commands, GpuView3D& view, FrameCtx& ctx,
                               RenderDebugStats3D& stats) {
    if (!_fog_volume_pipeline || !_fog_volume_integrate_pipeline || !_fog_volume_apply_shader || !view._ao_depth ||
        !_point_sampler) {
        return false;
    }
    const Scene3D& scene = ctx.scene;
    const Lights3D& lights = scene.lights;
    const VolumetricFog3D& settings = scene.fog.volumetric;
    // The local maps the main pass reads (none: every light is unshadowed in the fog as it is on surfaces).
    const GpuTexture* local_maps = ctx.local_depth                                             ? ctx.local_depth
                                   : ctx.lights_variant && _local_map && !_local_views.empty() ? &_local_map
                                                                                               : nullptr;
    // The lights the frame chose (those whose reach meets the view), as the light grid has them, their colour times the
    // fog's intensity and their own `volumetric`.
    const f32 intensity = std::max(settings.intensity, 0.0f);
    std::vector<GridLight> list;
    list.reserve(ctx.chosen.size() + ctx.spots.size());
    for (std::size_t j = 0; j < ctx.chosen.size(); ++j) {
        const PointLightSource3D& l = *ctx.chosen[j].second;
        const f32 k = intensity * std::max(l.volumetric, 0.0f);
        if (k <= 0.0f) {
            continue;
        }
        GridLight g{};
        put(g.at, l.position, l.radius);
        const f32 size = std::max(l.size, 0.01f);
        put_color(g.colour, {l.color.r * k, l.color.g * k, l.color.b * k}, size * size);
        put(g.axis, {}, -2.0f);
        const f32 layer = local_maps && j < ctx.point_layers.size() ? ctx.point_layers[j] : -1.0f;
        put(g.cone, {0.0f, layer, 0.0f}, 0.0f);
        list.push_back(g);
    }
    for (std::size_t s = 0; s < ctx.spots.size(); ++s) {
        const SpotLightSource3D& l = lights.spots[ctx.spots[s]];
        const f32 k = intensity * std::max(l.volumetric, 0.0f);
        if (k <= 0.0f) {
            continue;
        }
        const SpotCone3D cone = spot_cone(l);
        GridLight g{};
        put(g.at, l.position, l.radius);
        const f32 size = std::max(l.size, 0.01f);
        put_color(g.colour, {l.color.r * k, l.color.g * k, l.color.b * k}, size * size);
        put(g.axis, cone.axis, cone.cos_outer);
        const f32 layer = local_maps && s < ctx.spot_layers.size() ? ctx.spot_layers[s] : -1.0f;
        put(g.cone, {cone.scale, layer, 0.0f}, 0.0f);
        list.push_back(g);
    }
    // The sun and the fill light (VolumetricFog3D::sun_and_moon), scattered as the main pass's fog scatters the sun.
    const Fog3D& fog = scene.fog;
    const auto shines = [](const DirectionalLight3D& l) {
        return l.color.r + l.color.g + l.color.b > 0.0f && length_squared(l.direction) > 0.0f;
    };
    const bool directional = settings.sun_and_moon && fog.sun_scatter > 0.0f;
    const bool sun = directional && shines(lights.sun);
    const bool fill = directional && shines(lights.fill);
    if (list.empty() && !sun && !fill) {
        // Nothing lights the air: nothing to add, and no history to keep (a light coming back starts afresh).
        view._fog_volume_valid = false;
        return false;
    }

    // The volume's shape: tiles of the view by slices of its depth.
    const u32 tile = settings.tile != 0
                         ? std::clamp(settings.tile, 4u, 64u)
                         : std::max(8u, static_cast<u32>(std::lround(static_cast<f32>(view._size.y) / 90.0f)));
    const std::array<u32, 3> cells{(static_cast<u32>(std::max(view._size.x, 1)) + tile - 1) / tile,
                                   (static_cast<u32>(std::max(view._size.y, 1)) + tile - 1) / tile,
                                   std::clamp(settings.slices, 8u, 256u)};
    const f32 depth = std::max(settings.distance, 0.01f);
    try {
        if (!view._fog_volume_sum || view._fog_volume_cells != cells) {
            constexpr SDL_GPUTextureUsageFlags usage =
                SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
            for (GpuTexture& t : view._fog_volume) {
                t = _device->create_volume(cells[0], cells[1], cells[2], SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                           usage);
            }
            view._fog_volume_sum =
                _device->create_volume(cells[0], cells[1], cells[2], SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, usage);
            for (GpuTexture& t : view._fog_volume_reach) {
                t = _device->create_target(cells[0], cells[1], SDL_GPU_TEXTUREFORMAT_R32_FLOAT, usage);
            }
            view._fog_volume_cells = cells;
            view._fog_volume_valid = false;
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the volume of the lights' light in the fog could not be made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        view._fog_volume = {};
        view._fog_volume_sum = {};
        view._fog_volume_reach = {};
        view._fog_volume_cells = {};
        view._fog_volume_valid = false;
        return false;
    }

    // The view's rays at view depth 1, from the camera's matrices without the jitter of temporal anti-aliasing.
    const Camera3D& camera = scene.camera;
    const Vec3f eye = camera.position, forward = camera.forward();
    const Mat4f view_projection = camera.view_projection(ctx.aspect);
    const Mat4f to_world = view_projection.inverse();
    const auto ray = [&](f32 x, f32 y) {
        const Vec4f p = to_world * Vec4f{x, y, 0.5f, 1.0f};
        const Vec3f r = Vec3f{p.x / p.w, p.y / p.w, p.z / p.w} - eye;
        return r * (1.0f / dot(r, forward));
    };
    const Vec3f ray00 = ray(-1.0f, 1.0f), ray_x = ray(1.0f, 1.0f) - ray00, ray_y = ray(-1.0f, -1.0f) - ray00;

    // The history is the last frame's volume when it was made in the same shape and depth (and not reset since), from
    // about the same place: a camera that jumped more than a twentieth of the volume's depth or turned more than 30
    // degrees in a frame is a cut (a picture's camera put somewhere new) whose last volume would smear light from
    // elsewhere over the first frames.
    const f32 history = std::clamp(settings.history, 0.0f, 0.98f);
    const bool cut =
        length(eye - view._fog_volume_eye) > 0.05f * depth || dot(forward, view._fog_volume_forward) < 0.866f;
    const bool previous = view._fog_volume_valid && view._fog_volume_depth == depth && history > 0.0f && !cut;
    // Each frame's points moved within their cells by an R2 sequence in three dimensions (the history averages them);
    // without a history, the cells' middles.
    const f32 n = static_cast<f32>(view._fog_volume_frame++ % 4096u);
    const Vec3f jitter =
        history > 0.0f ? Vec3f{std::fmod(0.5f + n * 0.8191725134f, 1.0f), std::fmod(0.5f + n * 0.6710436067f, 1.0f),
                               std::fmod(0.5f + n * 0.5497004779f, 1.0f)}
                       : Vec3f{0.5f, 0.5f, 0.5f};
    FogVolumeUniforms u{};
    put(u.eye, eye, depth);
    put(u.forward, forward, static_cast<f32>(list.size()));
    put(u.ray00, ray00, 0.0f);
    put(u.ray_x, ray_x, 0.0f);
    put(u.ray_y, ray_y, 0.0f);
    put(u.size, {static_cast<f32>(cells[0]), static_cast<f32>(cells[1]), static_cast<f32>(cells[2])},
        previous ? history : 0.0f);
    put(u.jitter, jitter, std::clamp(settings.anisotropy, -0.9f, 0.9f));
    std::memcpy(u.previous, view._fog_volume_previous.m, sizeof(u.previous));
    // (w: 1 lights every cell: RenderDebugOptions3D::fog_volume_cull off.)
    put(u.previous_eye, view._fog_volume_eye, scene.debug.fog_volume_cull ? 0.0f : 1.0f);
    put(u.previous_forward, view._fog_volume_forward, previous ? 1.0f : 0.0f);
    fill_fog(u.fog, scene.fog, scene.sky, false);
    if (sun) {
        put(u.sun, normalize(lights.sun.direction),
            ctx.shadows ? std::clamp(lights.sun_shadow_strength, 0.0f, 1.0f) : 0.0f);
        put_color(u.sun_light, lights.sun.color, 0.0f);
    }
    if (fill) {
        put(u.fill, normalize(lights.fill.direction), 0.0f);
        put_color(u.fill_light, lights.fill.color, 0.0f);
    }
    // The sun's cascades as the main pass has them (one map: cascade 0 over the whole area), as fog_sun reads them.
    if (sun && ctx.shadows) {
        u32 count = 1;
        f32 reach = lights.shadow_distance > 0.0f ? lights.shadow_distance : 100.0f;
        if (ctx.cascades > 1) {
            count = ctx.cascades;
            for (u32 k = 0; k < count; ++k) {
                const ShadowCascade3D& c = ctx.plan.cascade[k];
                std::memcpy(u.sun_matrix + 16 * k, c.view_projection.m, 16 * sizeof(f32));
                u.sun_end[k] = c.slice_far;
                u.sun_bias[k] = std::max(lights.shadow_bias, 0.0f) * c.texel_world / c.depth_range;
            }
            reach = ctx.plan.cascade[count - 1].slice_far;
        } else {
            std::memcpy(u.sun_matrix, ctx.light_vp.m, 16 * sizeof(f32));
            u.sun_bias[0] = std::max(lights.shadow_bias, 0.0f) * ctx.texel_world / ctx.depth_range;
        }
        put(u.sun_shadow, {static_cast<f32>(count), reach, 0.0f}, 0.0f);
    }
    if (sun && ctx.cloud_map) {
        std::memcpy(u.cloud_map, ctx.cloud_map_at, sizeof(u.cloud_map));
        std::memcpy(u.cloud_toward, ctx.cloud_toward, sizeof(u.cloud_toward));
    }
    // The local and moon blocks as the main pass's (the moon's cascades only where its map was made).
    const bool moon_map = fill && ctx.moon_cascades > 0 && _moon_map;
    LocalLightUniforms locals_block = ctx.lu;
    if (!moon_map) {
        locals_block.counts[1] = 0.0f;
    }

    const u32 lit_by = static_cast<u32>(list.size());
    if (list.empty()) {
        list.push_back(GridLight{}); // (bound, never read: the count is 0)
    }
    const u32 light_bytes = static_cast<u32>(list.size() * sizeof(GridLight));
    ensure_buffer(_fog_lights, light_bytes, 64 * sizeof(GridLight), SDL_GPU_BUFFERUSAGE_COMPUTE_STORAGE_READ);
    _device->upload_storage_buffer(_fog_lights->handle(), 0, light_bytes, list.data(), /*cycle=*/true);

    // How deep each column's cells are lit: its tile's farthest surface (the pre-pass's depth), then the farthest of
    // its 3 x 3 neighbourhood (the adding pass reads a column's sums bilinearly with its neighbours').
    {
        const Mat4f inverse = ctx.main_projection.inverse();
        FogReachUniforms ru{};
        const f32 zw[4] = {inverse.at(2, 2), inverse.at(2, 3), inverse.at(3, 2), inverse.at(3, 3)};
        std::memcpy(ru.unproject_zw, zw, sizeof(zw));
        put(ru.sizes,
            {static_cast<f32>(cells[0]), static_cast<f32>(cells[1]), static_cast<f32>(view._ao_depth.width())},
            static_cast<f32>(view._ao_depth.height()));
        for (u32 step = 0; step < 2; ++step) {
            put(ru.tile,
                {static_cast<f32>(view._ao_depth.width()) / static_cast<f32>(cells[0]),
                 static_cast<f32>(view._ao_depth.height()) / static_cast<f32>(cells[1]), static_cast<f32>(step)},
                0.0f);
            const SDL_GPUStorageTextureReadWriteBinding out{.texture = view._fog_volume_reach[step].handle(),
                                                            .cycle = true};
            SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &out, 1, nullptr, 0);
            if (!pass) {
                return false;
            }
            const SDL_GPUTextureSamplerBinding in{
                step == 0 ? view._ao_depth.handle() : view._fog_volume_reach[0].handle(), _point_sampler};
            SDL_BindGPUComputePipeline(pass, _fog_volume_depth_pipeline);
            SDL_BindGPUComputeSamplers(pass, 0, &in, 1);
            SDL_PushGPUComputeUniformData(commands, 0, &ru, sizeof(ru));
            SDL_DispatchGPUCompute(pass, (cells[0] + 7) / 8, (cells[1] + 7) / 8, 1);
            SDL_EndGPUComputePass(pass);
        }
    }

    const u32 written = view._fog_volume_written ^ 1u;
    {
        const SDL_GPUStorageTextureReadWriteBinding out{.texture = view._fog_volume[written].handle(), .cycle = true};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &out, 1, nullptr, 0);
        if (!pass) {
            return false;
        }
        const std::array<SDL_GPUTextureSamplerBinding, 6> samplers{
            SDL_GPUTextureSamplerBinding{local_maps ? local_maps->handle() : _no_shadow.handle(), _compare_sampler},
            SDL_GPUTextureSamplerBinding{view._fog_volume[view._fog_volume_written].handle(), _owner->_sampler_linear},
            SDL_GPUTextureSamplerBinding{sun && ctx.shadows ? _shadow_map.handle() : _no_shadow.handle(),
                                         _compare_sampler},
            SDL_GPUTextureSamplerBinding{moon_map ? _moon_map.handle() : _no_shadow.handle(), _compare_sampler},
            SDL_GPUTextureSamplerBinding{view._fog_volume_reach[1].handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{ctx.cloud_map ? view._cloud_shadow.handle() : _owner->_white.handle(),
                                         _owner->_sampler_linear}};
        SDL_GPUBuffer* buffer = _fog_lights->handle();
        SDL_BindGPUComputePipeline(pass, _fog_volume_pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, samplers.data(), static_cast<u32>(samplers.size()));
        SDL_BindGPUComputeStorageBuffers(pass, 0, &buffer, 1);
        SDL_PushGPUComputeUniformData(commands, 0, &u, sizeof(u));
        SDL_PushGPUComputeUniformData(commands, 1, &locals_block, sizeof(locals_block));
        SDL_DispatchGPUCompute(pass, (cells[0] + 3) / 4, (cells[1] + 3) / 4, (cells[2] + 3) / 4);
        SDL_EndGPUComputePass(pass);
    }
    {
        FogIntegrateUniforms iu{};
        put(iu.eye, eye, depth);
        put(iu.ray00, ray00, 0.0f);
        put(iu.ray_x, ray_x, 0.0f);
        put(iu.ray_y, ray_y, 0.0f);
        put(iu.size, {static_cast<f32>(cells[0]), static_cast<f32>(cells[1]), static_cast<f32>(cells[2])},
            1.0f - std::clamp(scene.fog.max_opacity, 0.0f, 1.0f));
        const SDL_GPUStorageTextureReadWriteBinding out{.texture = view._fog_volume_sum.handle(), .cycle = true};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &out, 1, nullptr, 0);
        if (!pass) {
            return false;
        }
        const std::array<SDL_GPUTextureSamplerBinding, 2> lit{
            SDL_GPUTextureSamplerBinding{view._fog_volume[written].handle(), _point_sampler},
            SDL_GPUTextureSamplerBinding{view._fog_volume_reach[1].handle(), _point_sampler}};
        SDL_BindGPUComputePipeline(pass, _fog_volume_integrate_pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, lit.data(), static_cast<u32>(lit.size()));
        SDL_PushGPUComputeUniformData(commands, 0, &iu, sizeof(iu));
        SDL_DispatchGPUCompute(pass, (cells[0] + 7) / 8, (cells[1] + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
    }
    view._fog_volume_written = written;
    view._fog_volume_valid = true;
    view._fog_volume_previous = view_projection;
    view._fog_volume_eye = eye;
    view._fog_volume_forward = forward;
    view._fog_volume_depth = depth;

    // What fog_volume_apply reads the sums with: the pre-pass's depth (as it was drawn: jittered) to view depth.
    FogVolumeApplyUniforms& a = ctx.fog_volume_uniforms;
    a = {};
    std::memcpy(a.to_world, camera.view().inverse().m, sizeof(a.to_world));
    const Mat4f inverse = ctx.main_projection.inverse();
    const f32 xy[4] = {inverse.at(0, 0), inverse.at(1, 1), inverse.at(0, 3), inverse.at(1, 3)};
    const f32 zw[4] = {inverse.at(2, 2), inverse.at(2, 3), inverse.at(3, 2), inverse.at(3, 3)};
    std::memcpy(a.unproject_xy, xy, sizeof(xy));
    std::memcpy(a.unproject_zw, zw, sizeof(zw));
    put(a.sizes,
        {static_cast<f32>(view._size.x), static_cast<f32>(view._size.y), static_cast<f32>(view._ao_depth.width())},
        static_cast<f32>(view._ao_depth.height()));
    put(a.forward, forward, depth);
    put(a.cells, {static_cast<f32>(cells[0]), static_cast<f32>(cells[1]), static_cast<f32>(cells[2])},
        sun ? 1.0f : 0.0f);
    put(a.eye, eye, 0.0f);
    if (sun) {
        put(a.sun, normalize(lights.sun.direction), 0.0f);
        put_color(a.sun_light, lights.sun.color, 0.0f);
    }
    fill_fog(a.fog, scene.fog, scene.sky, false);
    ctx.fog_volume_sun = sun;
    stats.fog_volume = true;
    stats.fog_volume_lights = lit_by;
    stats.fog_volume_cells = cells[0] * cells[1] * cells[2];
    return true;
}

bool GpuRenderer3D::fog_volume_apply(FrameCtx& ctx, SDL_GPURenderPass* pass, SDL_GPUTextureFormat depth_format,
                                     SDL_GPUTextureFormat format, u32 samples) {
    GpuView3D* view = ctx.view;
    SDL_GPUGraphicsPipeline* p = _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                                       .fragment = _fog_volume_apply_shader.handle(),
                                                                       .blend = GpuBlendMode::PremultipliedAdditive,
                                                                       .format = format,
                                                                       .layout = GpuVertexLayout::None,
                                                                       .depth_stencil = depth_format,
                                                                       .samples = sample_count(samples)});
    if (!p) {
        return false;
    }
    SDL_BindGPUGraphicsPipeline(pass, p);
    const std::array<SDL_GPUTextureSamplerBinding, 2> samplers{
        SDL_GPUTextureSamplerBinding{view->_ao_depth.handle(), _point_sampler},
        SDL_GPUTextureSamplerBinding{view->_fog_volume_sum.handle(), _owner->_sampler_linear}};
    SDL_BindGPUFragmentSamplers(pass, 0, samplers.data(), 2);
    SDL_PushGPUFragmentUniformData(ctx.commands, 0, &ctx.fog_volume_uniforms, sizeof(ctx.fog_volume_uniforms));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    return true;
}

void GpuRenderer3D::fog_volume_apply(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    // The picture the main pass drew (a float one: see fog_volume's caller), resolved from its samples.
    SDL_GPUTexture* picture = view->_hdr ? view->_scene.handle() : ctx.taa ? view->_taa_in.handle() : nullptr;
    SDL_GPUGraphicsPipeline* p = fullscreen_additive(_fog_volume_apply_shader.handle(), hdr_format);
    if (!picture || !p) {
        return;
    }
    SDL_GPUColorTargetInfo target{};
    target.texture = picture;
    target.load_op = SDL_GPU_LOADOP_LOAD;
    target.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(ctx.commands, &target, 1, nullptr);
    if (!pass) {
        return;
    }
    set_viewport(pass, view->_size.x, view->_size.y);
    SDL_BindGPUGraphicsPipeline(pass, p);
    const std::array<SDL_GPUTextureSamplerBinding, 2> samplers{
        SDL_GPUTextureSamplerBinding{view->_ao_depth.handle(), _point_sampler},
        SDL_GPUTextureSamplerBinding{view->_fog_volume_sum.handle(), _owner->_sampler_linear}};
    SDL_BindGPUFragmentSamplers(pass, 0, samplers.data(), 2);
    SDL_PushGPUFragmentUniformData(ctx.commands, 0, &ctx.fog_volume_uniforms, sizeof(ctx.fog_volume_uniforms));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(pass);
}

void GpuRenderer3D::make_cloud_params(FrameCtx& ctx) {
    if (ctx.cloud_params_made) {
        return;
    }
    ctx.cloud_params_made = true;
    const Scene3D& scene = ctx.scene;
    const Clouds3D& c = scene.clouds;
    const f32 bottom = std::min(c.bottom, c.top), top = std::max(c.bottom, c.top);
    const f32 radius = std::max(c.planet_radius, 1000.0f);
    // The light the clouds are lit by: the sun while it reaches the layer's top (under the procedural sky, at each
    // cloud's height through the air above it), else the fill light (the moon) when it shines.
    const Lights3D& lights = scene.lights;
    const auto shines = [](const DirectionalLight3D& l) {
        return l.color.r + l.color.g + l.color.b > 0.0f && length_squared(l.direction) > 0.0f;
    };
    const bool atmosphere = scene.sky.enabled && scene.sky.mode == SkyMode3D::Procedural;
    const Vec3f sun = length_squared(lights.sun.direction) > 0.0f ? normalize(lights.sun.direction) : Vec3f{0, 1, 0};
    const bool sun_lights =
        atmosphere ? sun.y + std::sqrt(2.0f * std::max(top, 0.0f) / radius) > -0.01f : shines(lights.sun);
    const bool by_sun = sun_lights || !shines(lights.fill);
    const Vec3f toward = by_sun ? sun : normalize(lights.fill.direction);
    const LinearRgb light_color = by_sun ? lights.sun.color : lights.fill.color;
    LinearRgb above = lights.ambient,
              below = lights.ground_ambient.enabled ? lights.ground_ambient.color : lights.ambient;
    if (atmosphere) {
        _cloud_ambient.update(scene.sky, sun);
        above = _cloud_ambient.ambient;
        below = _cloud_ambient.ground;
    }

    CloudParamUniforms& k = ctx.cloud_params;
    put(k.layer, {bottom, top, 0.5f / radius}, std::max(c.distance, 0.0f));
    put(k.scales,
        {1.0f / std::max(c.shape_scale, 1.0f), 1.0f / std::max(c.detail_scale, 1.0f),
         1.0f / std::max(c.weather_scale, 1.0f)},
        std::clamp(c.erosion, 0.0f, 1.0f));
    put(k.cover, {std::clamp(c.coverage, 0.0f, 1.0f), std::clamp(c.kind, 0.0f, 1.0f), c.density},
        static_cast<f32>(std::clamp(c.steps, 16u, 256u)));
    const f32 time = scene.time;
    put(k.shape_offset, c.wind * -time, static_cast<f32>(std::clamp(c.light_steps, 2u, 16u)));
    put(k.detail_offset, c.wind * (-1.4f * time), std::max(c.ambient, 0.0f));
    k.phase[0] = std::clamp(c.forward, -0.95f, 0.95f);
    k.phase[1] = std::clamp(c.backward, -0.95f, 0.95f);
    k.phase[2] = std::clamp(c.backward_share, 0.0f, 1.0f);
    k.phase[3] = std::clamp(c.multiple_scattering, 0.0f, 0.95f);
    put(k.light, toward, by_sun && atmosphere ? 1.0f : 0.0f);
    put_color(k.light_color, light_color, top - bottom);
    put_color(k.ambient_top, above, 0.0f);
    put_color(k.ambient_bottom, below, atmosphere ? 1.0f : 0.0f);
    put_color(k.sun_light, lights.sun.color, ctx.fog ? 1.0f : 0.0f);
    fill_atmosphere(ctx.cloud_atmosphere, scene.sky, sun);
}

SDL_GPUTexture* GpuRenderer3D::cloud_weather(const Scene3D& scene) const {
    const auto* map = dynamic_cast<const GpuTextureBackend*>(scene.clouds.weather_map.backend().get());
    return map && map->texture() ? map->texture().handle() : _cloud_weather.handle();
}

bool GpuRenderer3D::make_cloud_noise(SDL_GPUCommandBuffer* commands, RenderDebugStats3D& stats) {
    if (_cloud_shape && _cloud_detail && _cloud_weather) {
        return true;
    }
    using cloud_model::Noise;
    constexpr SDL_GPUTextureUsageFlags usage =
        SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
    constexpr SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    try {
        _cloud_shape = _device->create_volume(cloud_model::shape_size, cloud_model::shape_size, cloud_model::shape_size,
                                              format, usage);
        _cloud_detail = _device->create_volume(cloud_model::detail_size, cloud_model::detail_size,
                                               cloud_model::detail_size, format, usage);
        _cloud_weather = _device->create_target(cloud_model::weather_size, cloud_model::weather_size, format, usage);
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the clouds' noise could not be made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        _cloud_shape = {};
        _cloud_detail = {};
        _cloud_weather = {};
        return false;
    }
    const std::array<std::pair<const GpuTexture*, Noise>, 2> made{
        {{&_cloud_shape, Noise::Shape}, {&_cloud_detail, Noise::Detail}}};
    for (const auto& [texture, noise] : made) {
        const u32 size = noise == Noise::Shape ? cloud_model::shape_size : cloud_model::detail_size;
        const u32 deep = size;
        const SDL_GPUStorageTextureReadWriteBinding out{.texture = texture->handle(), .cycle = false};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &out, 1, nullptr, 0);
        if (!pass) {
            _cloud_shape = {};
            return false;
        }
        const std::array<u32, 4> u{static_cast<u32>(noise), size, deep, 0u};
        SDL_BindGPUComputePipeline(pass, _cloud_noise_pipeline);
        SDL_PushGPUComputeUniformData(commands, 0, u.data(), sizeof(u));
        SDL_DispatchGPUCompute(pass, (size + 3) / 4, (size + 3) / 4, (deep + 3) / 4);
        SDL_EndGPUComputePass(pass);
    }
    // The default coverage map, a plane of noise (cloud_weather.comp).
    {
        const SDL_GPUStorageTextureReadWriteBinding out{.texture = _cloud_weather.handle(), .cycle = false};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, &out, 1, nullptr, 0);
        if (!pass) {
            _cloud_shape = {};
            return false;
        }
        const std::array<u32, 4> u{cloud_model::weather_size, 0u, 0u, 0u};
        SDL_BindGPUComputePipeline(pass, _cloud_weather_pipeline);
        SDL_PushGPUComputeUniformData(commands, 0, u.data(), sizeof(u));
        SDL_DispatchGPUCompute(pass, (cloud_model::weather_size + 7) / 8, (cloud_model::weather_size + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
    }
    stats.clouds_noise_made = true;
    return true;
}

bool GpuRenderer3D::clouds(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    const Clouds3D& c = scene.clouds;
    RenderDebugStats3D& stats = ctx.stats;
    const Camera3D& camera = scene.camera;
    const bool wanted = !ctx.surface_only && clouds_possible(c, camera);
    if (!wanted || !_clouds_trace_pipeline || !_clouds_apply_shader) {
        if (wanted) {
            warn_once(_clouds_warned, "3D: volumetric clouds asked for, but this device cannot draw them: not drawn");
        }
        if (view->_clouds_raw) {
            view->_clouds_raw = {};
            view->_clouds_raw_distance = {};
            view->_clouds = {};
            view->_clouds_distance = {};
        }
        view->_cloud_shadow = {};
        view->_cloud_screen = {};
        view->_clouds_valid = false;
        return false;
    }
    SDL_GPUCommandBuffer* commands = ctx.commands;
    if (!make_cloud_noise(commands, stats)) {
        return false;
    }
    // Their shadow, for the pre-pass's surfaces and the fog's sun (both in the pre-pass, after this).
    make_cloud_params(ctx);
    ctx.cloud_map = ctx.cloud_shadow_wanted && cloud_shadow_map(ctx, &ctx.cloud_params);
    if (!ctx.cloud_map) {
        view->_cloud_shadow = {};
        view->_cloud_screen = {};
    }
    return true;
}

bool GpuRenderer3D::clouds_trace(FrameCtx& ctx) {
    if (!ctx.clouds_ready) {
        return false;
    }
    GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    const Clouds3D& c = scene.clouds;
    RenderDebugStats3D& stats = ctx.stats;
    const Camera3D& camera = scene.camera;
    SDL_GPUCommandBuffer* commands = ctx.commands;

    // The walk's size: Clouds3D::resolution of the main pass's.
    const Vec2i extent = view->extent();
    const f32 scale = std::clamp(c.resolution, 0.25f, 1.0f);
    const u32 w = static_cast<u32>(std::max(1L, std::lround(static_cast<f32>(extent.x) * scale)));
    const u32 h = static_cast<u32>(std::max(1L, std::lround(static_cast<f32>(extent.y) * scale)));
    try {
        if (!view->_clouds_raw || view->_clouds_raw.width() != w || view->_clouds_raw.height() != h) {
            constexpr SDL_GPUTextureUsageFlags usage =
                SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE;
            view->_clouds_raw = _device->create_target(w, h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, usage);
            view->_clouds_raw_distance = _device->create_target(w, h, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, usage);
            for (u32 k = 0; k < 2; ++k) {
                view->_clouds[k] = _device->create_target(w, h, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT, usage);
                view->_clouds_distance[k] = _device->create_target(w, h, SDL_GPU_TEXTUREFORMAT_R32_FLOAT, usage);
            }
            view->_clouds_valid = false;
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the clouds' pictures could not be made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        view->_clouds_raw = {};
        view->_clouds_raw_distance = {};
        view->_clouds = {};
        view->_clouds_distance = {};
        view->_clouds_valid = false;
        return false;
    }

    // The rays, from the camera's matrices without the jitter of temporal anti-aliasing.
    const Vec3f eye = camera.position, forward = camera.forward();
    const Mat4f view_projection = camera.view_projection(ctx.aspect);
    const Mat4f to_world = view_projection.inverse();
    const f32 bottom = std::min(c.bottom, c.top);

    // The history: the last frame's blend when made at this size (and not reset since), from about the same place (a
    // jump of more than a twentieth of the way to the clouds, or a turn of more than 30 degrees, is a cut).
    const f32 history = std::clamp(c.history, 0.0f, 0.98f);
    const f32 to_clouds = std::max(std::abs(bottom - eye.y), 100.0f);
    const bool cut =
        length(eye - view->_clouds_eye) > 0.05f * to_clouds || dot(forward, view->_clouds_forward) < 0.866f;
    const bool previous = view->_clouds_valid && history > 0.0f && !cut;

    CloudTraceUniforms u{};
    std::memcpy(u.to_world, to_world.m, sizeof(u.to_world));
    put(u.eye, eye, static_cast<f32>(view->_clouds_frame++ % 4096u));
    const f32 orthographic = camera.projection == Projection3D::Orthographic ? 1.0f : 0.0f;
    put(u.size, {static_cast<f32>(w), static_cast<f32>(h), orthographic}, 0.0f);
    u.clouds = ctx.cloud_params;
    u.atmosphere = ctx.cloud_atmosphere;
    if (ctx.fog) {
        fill_fog(u.fog, scene.fog, scene.sky, false);
    }
    // Where the pre-pass drew, each ray stops at the farthest surface its texel covers (a mountain in the clouds, the
    // plane flying through them): the clouds in front of it, none past it.
    const bool depth = ctx.prepass_ran && view->_ao_depth && _point_sampler;
    if (depth) {
        const Unprojection unproject = unproject_coefficients(ctx.main_projection);
        std::memcpy(u.unproject_xy, unproject.xy, sizeof(unproject.xy));
        std::memcpy(u.unproject_zw, unproject.zw, sizeof(unproject.zw));
        put(u.depth, {static_cast<f32>(extent.x), static_cast<f32>(extent.y), 1.0f}, 0.0f); // (the part of it drawn)
    }
    {
        const std::array<SDL_GPUStorageTextureReadWriteBinding, 2> out{
            SDL_GPUStorageTextureReadWriteBinding{.texture = view->_clouds_raw.handle(), .cycle = true},
            SDL_GPUStorageTextureReadWriteBinding{.texture = view->_clouds_raw_distance.handle(), .cycle = true}};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, out.data(), 2, nullptr, 0);
        if (!pass) {
            return false;
        }
        const std::array<SDL_GPUTextureSamplerBinding, 4> noise{
            SDL_GPUTextureSamplerBinding{_cloud_shape.handle(), _cloud_sampler},
            SDL_GPUTextureSamplerBinding{_cloud_detail.handle(), _cloud_sampler},
            SDL_GPUTextureSamplerBinding{cloud_weather(ctx.scene), _cloud_sampler},
            SDL_GPUTextureSamplerBinding{depth ? view->_ao_depth.handle() : _owner->_white.handle(),
                                         depth ? _point_sampler : _owner->_sampler_linear}};
        SDL_BindGPUComputePipeline(pass, _clouds_trace_pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, noise.data(), static_cast<u32>(noise.size()));
        SDL_PushGPUComputeUniformData(commands, 0, &u, sizeof(u));
        SDL_DispatchGPUCompute(pass, (w + 7) / 8, (h + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
    }
    const u32 written = view->_clouds_written ^ 1u;
    {
        CloudResolveUniforms r{};
        std::memcpy(r.to_world, to_world.m, sizeof(r.to_world));
        std::memcpy(r.previous, view->_clouds_previous.m, sizeof(r.previous));
        put(r.eye, eye, orthographic);
        put(r.size, {static_cast<f32>(w), static_cast<f32>(h), history}, previous ? 1.0f : 0.0f);
        const std::array<SDL_GPUStorageTextureReadWriteBinding, 2> out{
            SDL_GPUStorageTextureReadWriteBinding{.texture = view->_clouds[written].handle(), .cycle = true},
            SDL_GPUStorageTextureReadWriteBinding{.texture = view->_clouds_distance[written].handle(), .cycle = true}};
        SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(commands, out.data(), 2, nullptr, 0);
        if (!pass) {
            return false;
        }
        SDL_GPUSampler* linear = _owner->_sampler_linear;
        const u32 last = view->_clouds_written;
        const std::array<SDL_GPUTextureSamplerBinding, 4> in{
            SDL_GPUTextureSamplerBinding{view->_clouds_raw.handle(), linear},
            SDL_GPUTextureSamplerBinding{view->_clouds_raw_distance.handle(), linear},
            SDL_GPUTextureSamplerBinding{view->_clouds[last].handle(), linear},
            SDL_GPUTextureSamplerBinding{view->_clouds_distance[last].handle(), linear}};
        SDL_BindGPUComputePipeline(pass, _clouds_resolve_pipeline);
        SDL_BindGPUComputeSamplers(pass, 0, in.data(), static_cast<u32>(in.size()));
        SDL_PushGPUComputeUniformData(commands, 0, &r, sizeof(r));
        SDL_DispatchGPUCompute(pass, (w + 7) / 8, (h + 7) / 8, 1);
        SDL_EndGPUComputePass(pass);
    }
    view->_clouds_written = written;
    view->_clouds_valid = true;
    view->_clouds_previous = view_projection;
    view->_clouds_eye = eye;
    view->_clouds_forward = forward;

    // What clouds_apply draws them with: the main pass's (jittered) view-projection, as the meshes are drawn.
    CloudApplyUniforms& a = ctx.clouds_uniforms;
    a = {};
    std::memcpy(a.inverse_view_projection, ctx.drawn[0].inverse().m, sizeof(a.inverse_view_projection));
    std::memcpy(a.view_projection, ctx.drawn[0].m, sizeof(a.view_projection));
    put(a.eye, eye, 0.0f);
    const bool encode = !ctx.taa && view->_format == SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM; // a gamma target
    put(a.target, {static_cast<f32>(extent.x), static_cast<f32>(extent.y), encode ? 1.0f : 0.0f}, orthographic);
    stats.clouds = true;
    stats.clouds_history = previous;
    stats.clouds_texels = w * h;
    stats.clouds_depth_bounded = depth;
    return true;
}

bool GpuRenderer3D::cloud_shadow_map(FrameCtx& ctx, const void* clouds_block) {
    GpuView3D* view = ctx.view;
    const Scene3D& scene = ctx.scene;
    const Clouds3D& c = scene.clouds;
    const u32 n = std::clamp(c.shadow_resolution, 64u, 2048u);
    try {
        if (!view->_cloud_shadow || view->_cloud_shadow.width() != n) {
            view->_cloud_shadow =
                _device->create_target(n, n, SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                       SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the clouds' shadow map could not be made",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        view->_cloud_shadow = {};
        return false;
    }
    // The square: on the plane at the layer's middle height, round where the camera's ray toward the sun crosses it
    // (so that what is near the camera is near its middle). The sun's height at least 0.05 for the walk (a sun lower
    // than three degrees lights the ground little).
    const f32 bottom = std::min(c.bottom, c.top), top = std::max(c.bottom, c.top);
    const f32 middle = 0.5f * (bottom + top);
    Vec3f toward = normalize(scene.lights.sun.direction);
    toward.y = std::max(toward.y, 0.05f);
    const Vec3f eye = scene.camera.position;
    const f32 along = (middle - eye.y) / toward.y;
    const f32 extent = std::max(c.shadow_extent, 100.0f);
    CloudShadowUniforms u{};
    put(u.map, {eye.x + toward.x * along, eye.z + toward.z * along, 1.0f / extent}, middle);
    put(u.toward, toward, static_cast<f32>(cloud_shadow_steps));
    put(u.size, {static_cast<f32>(n), 0.0f, 0.0f}, 0.0f);
    std::memcpy(&u.clouds, clouds_block, sizeof(u.clouds));
    std::memcpy(ctx.cloud_map_at, u.map, sizeof(u.map));
    put(ctx.cloud_toward, toward, std::clamp(c.shadow_strength, 0.0f, 1.0f));
    const SDL_GPUStorageTextureReadWriteBinding out{.texture = view->_cloud_shadow.handle(), .cycle = true};
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(ctx.commands, &out, 1, nullptr, 0);
    if (!pass) {
        return false;
    }
    const std::array<SDL_GPUTextureSamplerBinding, 3> noise{
        SDL_GPUTextureSamplerBinding{_cloud_shape.handle(), _cloud_sampler},
        SDL_GPUTextureSamplerBinding{_cloud_detail.handle(), _cloud_sampler},
        SDL_GPUTextureSamplerBinding{cloud_weather(ctx.scene), _cloud_sampler}};
    SDL_BindGPUComputePipeline(pass, _cloud_shadow_pipeline);
    SDL_BindGPUComputeSamplers(pass, 0, noise.data(), static_cast<u32>(noise.size()));
    SDL_PushGPUComputeUniformData(ctx.commands, 0, &u, sizeof(u));
    SDL_DispatchGPUCompute(pass, (n + 7) / 8, (n + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    ctx.stats.clouds_shadow_map = true;
    return true;
}

bool GpuRenderer3D::cloud_shadow_screen(FrameCtx& ctx) {
    GpuView3D* view = ctx.view;
    if (!_cloud_screen_pipeline || !view->_ao_depth || !_point_sampler) {
        return false;
    }
    const u32 w = view->_ao_depth.width(), h = view->_ao_depth.height();
    try {
        if (!view->_cloud_screen || view->_cloud_screen.width() != w || view->_cloud_screen.height() != h) {
            view->_cloud_screen = _device->create_target(
                w, h, contact_format, SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE);
        }
    } catch (const std::exception& e) {
        KIN_LOG_WARN_F("render", "3D: the clouds' shadow could not be laid",
                       (LogFields{{.name = "reason", .value = e.what()}}));
        view->_cloud_screen = {};
        return false;
    }
    CloudScreenUniforms u{};
    std::memcpy(u.to_world, ctx.scene.camera.view().inverse().m, sizeof(u.to_world));
    const Unprojection unproject = unproject_coefficients(ctx.main_projection);
    std::memcpy(u.unproject_xy, unproject.xy, sizeof(unproject.xy));
    std::memcpy(u.unproject_zw, unproject.zw, sizeof(unproject.zw));
    // (Over the part of the targets this view renders.)
    const Vec2i part = view->extent();
    put(u.sizes, {static_cast<f32>(part.x), static_cast<f32>(part.y), static_cast<f32>(part.x)},
        static_cast<f32>(part.y));
    std::memcpy(u.map, ctx.cloud_map_at, sizeof(u.map));
    std::memcpy(u.toward, ctx.cloud_toward, sizeof(u.toward));
    const SDL_GPUStorageTextureReadWriteBinding out{.texture = view->_cloud_screen.handle(), .cycle = true};
    SDL_GPUComputePass* pass = SDL_BeginGPUComputePass(ctx.commands, &out, 1, nullptr, 0);
    if (!pass) {
        return false;
    }
    const std::array<SDL_GPUTextureSamplerBinding, 3> in{
        SDL_GPUTextureSamplerBinding{view->_ao_depth.handle(), _point_sampler},
        SDL_GPUTextureSamplerBinding{view->_cloud_shadow.handle(), _owner->_sampler_linear},
        SDL_GPUTextureSamplerBinding{ctx.contacted ? view->_contact_raw.handle() : _owner->_white.handle(),
                                     _point_sampler}};
    SDL_BindGPUComputePipeline(pass, _cloud_screen_pipeline);
    SDL_BindGPUComputeSamplers(pass, 0, in.data(), static_cast<u32>(in.size()));
    SDL_PushGPUComputeUniformData(ctx.commands, 0, &u, sizeof(u));
    SDL_DispatchGPUCompute(pass, (static_cast<u32>(part.x) + 7) / 8, (static_cast<u32>(part.y) + 7) / 8, 1);
    SDL_EndGPUComputePass(pass);
    ctx.stats.clouds_shadowed = true;
    return true;
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::clouds_pipeline(SDL_GPUTextureFormat depth, SDL_GPUTextureFormat format,
                                                        u32 samples, bool velocity) const {
    if (!_clouds_apply_shader) {
        return nullptr;
    }
    // Premultiplied over what is drawn, tested (never written) against the meshes' depth at the clouds' own; the
    // velocity target (the main pass's with TAA and no pre-pass) is left alone: the sky's velocity stands for them.
    return _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                 .fragment = _clouds_apply_shader.handle(),
                                                 .blend = GpuBlendMode::Premultiplied,
                                                 .format = format,
                                                 .layout = GpuVertexLayout::None,
                                                 .depth_stencil = depth,
                                                 .depth = GpuDepthTest::Test,
                                                 .samples = sample_count(samples),
                                                 .extra_format = velocity ? hdr_format : SDL_GPU_TEXTUREFORMAT_INVALID,
                                                 .extra_write = false});
}

void GpuRenderer3D::clouds_apply(FrameCtx& ctx, SDL_GPURenderPass* pass, SDL_GPUTextureFormat depth_format,
                                 SDL_GPUTextureFormat format, u32 samples, bool velocity) {
    GpuView3D* view = ctx.view;
    SDL_GPUGraphicsPipeline* p = clouds_pipeline(depth_format, format, samples, velocity);
    if (!p) {
        return;
    }
    SDL_BindGPUGraphicsPipeline(pass, p);
    const u32 at = view->_clouds_written;
    const std::array<SDL_GPUTextureSamplerBinding, 2> samplers{
        SDL_GPUTextureSamplerBinding{view->_clouds[at].handle(), _owner->_sampler_linear},
        SDL_GPUTextureSamplerBinding{view->_clouds_distance[at].handle(), _owner->_sampler_linear}};
    SDL_BindGPUFragmentSamplers(pass, 0, samplers.data(), 2);
    SDL_PushGPUFragmentUniformData(ctx.commands, 0, &ctx.clouds_uniforms, sizeof(ctx.clouds_uniforms));
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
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

namespace {
// MotionBlur3D's numbers for a view `height` pixels high: the radius (pixels) of a smear of one UV a frame along an
// axis' pixels, the longest radius, and the tile that holds it (at least 8 pixels; the gather reaches one tile round).
struct BlurShape {
    f32 scale = 0.0f, longest = 0.0f;
    u32 tile = 8;
};
BlurShape blur_shape(const MotionBlur3D& blur, f32 height, f32 frame_step) {
    BlurShape shape;
    const f32 shutter = std::clamp(blur.shutter_angle, 0.0f, 360.0f) / 360.0f;
    // The motion over 1 / target_fps seconds instead of the frame's: the frame's motion times their ratio.
    const f32 rate = blur.target_fps > 0.0f && frame_step > 0.0f
                         ? std::clamp(1.0f / (blur.target_fps * frame_step), 0.0f, 8.0f)
                         : 1.0f;
    shape.scale = 0.5f * shutter * rate; // half: the pixel is in the middle of its smear
    shape.longest = 0.5f * std::clamp(blur.max_length, 0.0f, 0.25f) * height;
    shape.tile = std::clamp(static_cast<u32>(std::ceil(shape.longest)), 8u, 64u);
    shape.longest = std::min(shape.longest, static_cast<f32>(shape.tile));
    return shape;
}
} // namespace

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
        view->_taa_shadow_revision = ctx.shadow_revision;
        view->_taa_coverage_key = ctx.coverage_key;
        if (ctx.velocity_drawn) {
            std::swap(view->_ao_normals, view->_taa_motion); // this frame's velocity is the next one's past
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
            // (A capture borrowing a view's GI builds none of its own: that view's probes light it.)
            ctx.gi = !_gi_borrowed && gi_scene(ctx.commands, *view, scene, stats);
            return true;
        }
        case FrameStage3D::GiProbes: {
            if (_gi_borrowed) {
                ctx.gi_lit = _lights_available && _gi_borrowed->_gi.lit && _gi_borrowed->_gi.irradiance;
                ctx.lights_variant = ctx.lights_variant || ctx.gi_lit;
            } else if (ctx.gi) {
                const Mat4f to_environment =
                    Mat4f::rotation_y(ctx.sky_env_used ? 0.0f : -scene.lights.environment_rotation);
                ctx.gi_lit = _lights_available && gi_probes(ctx.commands, *view, scene, ctx.environment, to_environment,
                                                            stats, {ctx.portal_sun.lights.data(), ctx.portal_sun.count},
                                                            ctx.sun_depth ? ctx.sun_depth->handle() : nullptr,
                                                            ctx.sun_size ? 1.0f / f32(ctx.sun_size) : 0);
                ctx.lights_variant = ctx.lights_variant || ctx.gi_lit;
            }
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

bool GpuRenderer3D::warm_up(IViewBackend3D& base, const Scene3D& scene) {
    if (!validate_material_inputs(scene))
        return false;
    auto* view = dynamic_cast<GpuView3D*>(&base);
    if (!view || !_vertex_shader || !_fragment_shader) {
        return false;
    }
    // What setup_frame, prepass and the passes would ask for on a first render of `scene`, asked for now (pipeline()
    // and the ensure_ functions make what is missing and keep it).
    _gpu_markers = scene.debug.gpu_pass_markers;
    if (view->_output_format != _owner->_target_format && !make_targets(*view)) {
        return false;
    }
    const Lights3D& lights = scene.lights;
    const bool sun_shines = lights.sun.color.r + lights.sun.color.g + lights.sun.color.b > 0.0f;
    const Bounds3D& area = lights.shadow_area;
    const Vec3f area_size = area.size();
    const bool shadows = sun_shines && lights.sun_shadow_strength > 0.0f && area_size.x > 0 && area_size.y >= 0 &&
                         area_size.z > 0 && length_squared(lights.sun.direction) > 0;
    const bool ao = scene.ambient_occlusion.enabled && _ao_available;
    const bool contact =
        scene.contact_shadows.enabled && sun_shines && lights.sun_shadow_strength > 0.0f && _ao_available;
    const bool occlusion = scene.lod.enabled && scene.debug.gpu_culling && scene.lod.occlusion.enabled &&
                           _occlusion_available && _gpu_clusters;
    const std::array<const Scene3D*, 2> scenes{&scene, scene.overlay_if_any()};
    const auto custom_of = [](const Material3D& m) {
        return dynamic_cast<const GpuMaterialShader3D*>(m.shader.backend().get());
    };
    bool custom_shader = false;
    for (const Scene3D* s : scenes) {
        if (!s) {
            continue;
        }
        for (const Scene3D::Draw& draw : s->draws()) {
            custom_shader = custom_shader || custom_of(draw.material);
        }
    }
    bool taa =
        (scene.taa.enabled || (_capabilities.motion_blur && blur_without_taa(scene, view->_options.render_scale))) &&
        _taa_available;
    // Depth of field without temporal anti-aliasing reads the pre-pass's depth (in an HDR view).
    const bool dof_prepass = !taa && scene.camera_effects.depth_of_field.enabled && _capabilities.depth_of_field &&
                             view->_hdr && _ao_available && scene.camera.projection == Projection3D::Perspective;
    const bool soft = _soft_particles_available && _ao_available && scene_has_soft_particles(scene);
    const bool particles = _particles_available && (!scene.particle_draws().empty() ||
                                                    !scene.gpu_particle_draws().empty() || scene.weather.active());
    // (Off where nothing would read it: render_scene's.)
    const bool gi_wanted = scene.global_illumination.enabled && scene.global_illumination.probes.enabled &&
                           _gi_available && !gi_unread(scene);
    const bool decals = !scene.decals().empty() && _capabilities.decals && _ao_available;
    const bool cloud_shadow = _cloud_shadow_pipeline && _clouds_trace_pipeline &&
                              clouds_possible(scene.clouds, scene.camera) && scene.clouds.shadows && _ao_available;
    const bool morphs = std::ranges::any_of(scene.draws(), [](const Scene3D::Draw& d) {
        const auto* mesh = dynamic_cast<const GpuMesh3D*>(d.mesh.backend().get());
        return mesh && mesh->dynamic; // (its velocity is the pre-pass's, once it has moved)
    });
    const GpuBakedLighting3D* baked = baked_lighting(scene);
    const bool float_picture = taa || view->_hdr;
    const bool fog_sun_wanted = float_picture && _fog_sun_pipeline && scene.fog.enabled && scene.fog.sun_shadows &&
                                scene.fog.sun_scatter > 0.0f && scene.camera.projection == Projection3D::Perspective;
    const bool fog_volume_wanted =
        float_picture && _fog_volume_pipeline && fog_volume_possible(scene.fog, scene.camera);
    const bool ssr_wanted = scene.ssr.enabled && _ssr_pipeline && _ssr_dummy && _ao_available && _lights_available &&
                            scene.camera.projection == Projection3D::Perspective;
    const bool sss =
        _capabilities.subsurface && (taa || view->_hdr) && _ao_depth_format == _depth_format &&
        std::ranges::any_of(scene.draws(), [](const Scene3D::Draw& d) { return subsurface_material(d.material); });
    const bool needs_prepass = view->_post.filter || ao || contact || scene.lod.occlusion.enabled || soft ||
                               gi_wanted || fog_sun_wanted || fog_volume_wanted || ssr_wanted || sss || decals ||
                               cloud_shadow;
    if (taa) {
        taa = ensure_taa_targets(*view, scene.taa.sharpness > 0.0f) &&
              (needs_prepass || custom_shader || particles
                   ? ensure_ao_targets(*view, scene.ambient_occlusion.half_resolution, ao, contact, /*velocity=*/true)
                   : ensure_velocity_target(*view));
        if (taa && scene.camera_effects.depth_of_field.enabled && _capabilities.depth_of_field)
            (void)ensure_dof_targets(*view, scene.camera_effects.depth_of_field.autofocus);
        if (taa && scene.camera_effects.motion_blur.enabled && _capabilities.motion_blur)
            (void)ensure_blur_targets(*view,
                                      blur_shape(scene.camera_effects.motion_blur, f32(view->size().y), 0.0f).tile);
    } else if (view->_post.filter || ao || contact || soft || gi_wanted || fog_sun_wanted || fog_volume_wanted ||
               dof_prepass || sss || decals || cloud_shadow || ssr_wanted) {
        ensure_ao_targets(*view, scene.ambient_occlusion.half_resolution, ao, contact, /*velocity=*/false);
    }
    const auto config =
        frame_config(*view, scene,
                     {.geometry = needs_prepass || dof_prepass || (taa && (custom_shader || particles || morphs)),
                      .velocity = taa,
                      .gi = gi_wanted,
                      .ssr = ssr_wanted,
                      .fog_volume = fog_volume_wanted});
    if (!prepare_frame_plan(*view, config, scene.debug.graph_reference))
        return false;
    if (config.linear)
        _post.warm_up({view->_post, view->_options, view->_resolved->texture()}, view->_hdr, scene.camera_effects,
                      scene.sky.enabled);
    if (!taa)
        (void)ensure_drawn_targets(*view);
    if (sss)
        (void)ensure_sss_targets(*view);
    if (!taa && dof_prepass)
        (void)ensure_dof_targets(*view, scene.camera_effects.depth_of_field.autofocus);
    if (shadows) {
        ensure_shadow_map(lights.shadow_resolution, lights.shadow_cascades);
    }
    // Spot lights and local shadows (P3b): the light variants, and the maps the configured lights will want.
    const bool spot_shadows = std::any_of(lights.spots.begin(), lights.spots.end(),
                                          [](const SpotLightSource3D& l) { return l.shadow_enabled; });
    const bool point_shadows = std::any_of(lights.points.begin(), lights.points.end(),
                                           [](const PointLightSource3D& l) { return l.shadow_enabled; });
    const bool moon_shadow =
        lights.fill_shadow.enabled && lights.fill_shadow.strength > 0.0f && area_size.x > 0 && area_size.z > 0;
    const bool gi_lit = gi_wanted;
    const bool lights_on = _lights_available && (baked || !lights.spots.empty() || spot_shadows || point_shadows ||
                                                 moon_shadow || lights.sun_shadow_strength < 1.0f || gi_lit);
    if (lights_on && (spot_shadows || point_shadows) && _shadow_shader && _shadow_vertex_shader) {
        u32 side = 0;
        for (const SpotLightSource3D& l : lights.spots) {
            side = l.shadow_enabled ? std::max(side, local_resolution(l, lights)) : side;
        }
        for (const PointLightSource3D& l : lights.points) {
            side = l.shadow_enabled ? std::max(side, local_resolution(l, lights)) : side;
        }
        // The array as the most demanding lights that ask would fill it (the largest maps of each kind, up to its cap).
        side = std::bit_ceil(std::clamp(side, 64u, 4096u));
        const auto largest = [&](const auto& list, u32 cap) {
            std::vector<u32> sizes;
            for (const auto& l : list) {
                if (l.shadow_enabled) {
                    sizes.push_back(local_map_size(local_resolution(l, lights), side));
                }
            }
            std::sort(sizes.begin(), sizes.end(), std::greater<>());
            sizes.resize(std::min<std::size_t>(sizes.size(), cap));
            return sizes;
        };
        std::vector<std::pair<u32, u32>> maps;
        for (const u32 size : largest(lights.spots, std::min(lights.max_shadowed_spots, max_spot_shadow_maps))) {
            maps.push_back({static_cast<u32>(maps.size()), size});
        }
        u32 slot = 0;
        for (const u32 size : largest(lights.points, std::min(lights.max_shadowed_points, max_point_shadow_maps))) {
            for (u32 f = 0; f < cube_faces; ++f) {
                maps.push_back({max_spot_shadow_maps + cube_faces * slot + f, size});
            }
            ++slot;
        }
        std::array<LocalPlace, max_local_shadow_layers> places{};
        ensure_local_map(side, pack_local_maps(side, maps, places));
    }
    if (lights_on && moon_shadow && _shadow_shader && _shadow_vertex_shader) {
        const u32 res = lights.fill_shadow.resolution != 0 ? lights.fill_shadow.resolution : lights.shadow_resolution;
        ensure_moon_map(res, lights.fill_shadow.cascades);
    }
    const bool main_velocity = taa && !needs_prepass && !custom_shader && !particles;
    // Submitted particles may all be culled. Prepare the stock-mesh MRT path too,
    // so visibility cannot introduce a pipeline compile after warm_up().
    const bool culled_particle_velocity = taa && !needs_prepass && !custom_shader && particles;
    // The variants the bake's are chosen among (baked_variant), as each frame chooses them.
    RenderDebugStats3D unused_stats;
    FrameCtx bake_ctx{view, scene, unused_stats};
    bake_ctx.baked = baked;
    bake_ctx.lights_variant = lights_on;
    if (occlusion) {
        std::array<std::pair<u32, u32>, GpuView3D::max_hiz_levels> size{};
        u32 levels = 0;
        ensure_pyramid(*view, static_cast<u32>(view->_size.x), static_cast<u32>(view->_size.y), size, levels);
        if (!ao && !contact && !taa) {
            ensure_occluder_depth(*view); // no pre-pass makes the depth: a pass of its own
        }
        for (const bool cull : {true, false}) {
            for (const bool mask : {false, true}) {
                pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, cull, Pass::Occluder, mask);
            }
        }
        for (const Scene3D* s : scenes) {
            if (s &&
                std::any_of(s->draws().begin(), s->draws().end(), [](const Scene3D::Draw& d) { return d.skinned; })) {
                for (const bool cull : {true, false}) {
                    for (const bool mask : {false, true}) {
                        pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, cull, Pass::Occluder, mask, nullptr, false, true);
                    }
                }
                break;
            }
        }
    }
    // The draws' own pipelines, for each kind of draw the scene has.
    const SDL_GPUTextureFormat format = taa ? hdr_format : view->_format;
    const u32 samples = taa ? 1u : view->_samples;
    const Fog3D& fog = scene.fog;
    const bool fog_on =
        fog.enabled && (fog.density > 0.0f || fog.height_density > 0.0f) && fog.max_opacity > 0.0f && _fog_available;
    if (scene.sky.enabled && _sky_available) {
        if ((view->_hdr || taa) && _post._output_dither_shader) {
            fullscreen(_post._output_dither_shader.handle(), view->_output_format);
        }
        sky_pipeline(format, samples, main_velocity);
        if (culled_particle_velocity)
            sky_pipeline(format, samples, true);
        if (taa && !main_velocity) {
            sky_velocity_pipeline(_ao_depth_format);
        }
    }
    if (scene.lights.sky_lights_scene && _sky_env_shader) {
        fullscreen(_sky_env_shader.handle(), SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    }
    if (scene.clouds.enabled) {
        clouds_pipeline(_depth_format, format, samples, main_velocity);
        if (scene.lights.sky_lights_scene && _clouds_env_shader) {
            _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                  .fragment = _clouds_env_shader.handle(),
                                                  .blend = GpuBlendMode::Premultiplied,
                                                  .format = SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT,
                                                  .layout = GpuVertexLayout::None});
        }
    }
    if (decals && _decal_shader && _decal_vertex_shader) {
        const bool lit_by_bake = baked && _decal_baked_shader;
        for (const bool inside : {false, true})
            for (const Decal3D& d : scene.decals())
                decal_pipeline(format, sample_count(samples), inside, d.transform.determinant() < 0.0f, lit_by_bake);
    }
    if (taa && morphs && !main_velocity) {
        for (const bool cull : {true, false})
            velocity_pipeline(_ao_depth_format, cull, false, false);
    }
    // Particles and weather: the blend modes and soft variants the scene's batches use.
    if (_particles_available) {
        const auto warm = [&](const ParticleLook3D& look, bool gpu = false) {
            if (look.casts_shadow && _capabilities.particle_shadows &&
                (shadows || spot_shadows || point_shadows || moon_shadow))
                particle_cast_pipeline();
            const bool can_light = look.lit > 0 && (!lights.points.empty() || !lights.spots.empty());
            for (const bool local : {false, true}) {
                if (local && !can_light)
                    continue;
                const bool soft_batch = soft && look.soft;
                particle_pipeline(format, samples, look.blend, soft_batch, main_velocity, false, local, false, gpu);
                if (taa)
                    particle_pipeline(hdr_format, 1, look.blend, soft_batch, false, true, local, false, gpu);
            }
            if (look.receives_shadow && look.lit > 0 && _capabilities.particle_shadows &&
                (shadows || spot_shadows || point_shadows || moon_shadow)) {
                particle_pipeline(format, samples, look.blend, soft && look.soft, main_velocity, false, false, true,
                                  gpu);
                if (taa)
                    particle_pipeline(hdr_format, 1, look.blend, soft && look.soft, false, true, false, true, gpu);
            }
        };
        for (const Scene3D::ParticleDraw& d : scene.particle_draws()) {
            warm(d.look);
        }
        for (const auto& system : scene.gpu_particle_draws())
            warm(system.backend()->description().look, true);
        if (std::any_of(scene.gpu_particle_draws().begin(), scene.gpu_particle_draws().end(),
                        [](const auto& p) { return p.backend()->description().look.sort; })) {
            particle_composition_pipeline(format, samples, false);
            if (taa)
                particle_composition_pipeline(hdr_format, 1, true);
            fullscreen(_composition_atlas_shader.handle(), hdr_format);
        }
        for (const WeatherLayer3D* layer :
             {&scene.weather.rain, &scene.weather.snow, &scene.weather.dust, &scene.weather.mist}) {
            if (layer->intensity > 0.0f) {
                warm(layer->look);
                if (layer->splash > 0.0f && scene.weather.has_ground) {
                    warm(ParticleLook3D{}); // splashes are unlit, non-soft alpha rings
                }
            }
        }
    }
    for (u32 index = 0; index < 2; ++index) {
        if (!scenes[index]) {
            continue;
        }
        for (const Scene3D::Draw& draw : scenes[index]->draws()) {
            const auto* mesh = dynamic_cast<const GpuMesh3D*>(draw.mesh.backend().get());
            if (draw.count == 0 || !mesh) {
                continue;
            }
            const Material3D& m = draw.material;
            const auto selection = material_pipeline(m, draw.skinned, taa, main_velocity, fog_on, mesh);
            const auto* custom = selection.custom;
            const MeshPipelineRequest request{format, samples, selection, main_velocity, draw.skinned};
            const auto warm_mesh = [&](const MeshPipelineRequest& candidate) {
                pipeline(candidate);
                if (fog_on && !custom) {
                    auto fog = candidate;
                    fog.material.mask = false;
                    fog.material.unlit = Unlit::Off;
                    fog.fog = true;
                    pipeline(fog);
                }
                if (lights_on && !custom) {
                    auto lit = candidate;
                    lit.material.mask = false;
                    lit.material.unlit = Unlit::Off;
                    lit.lights = true;
                    if (baked) {
                        DrawRef ref;
                        ref.draw = &draw;
                        ref.mesh = mesh;
                        ref.scene = index;
                        ref.skinned = draw.skinned;
                        ref.retained = candidate.indexed ? 0u : ~0u;
                        bake_ctx.main_velocity = candidate.velocity;
                        lit.baked = baked_variant(bake_ctx, ref);
                    }
                    pipeline(lit);
                    if (fog_on) {
                        lit.fog = true;
                        pipeline(lit);
                    }
                }
            };
            warm_mesh(request);
            if (culled_particle_velocity) {
                auto alternate = request;
                alternate.velocity = true;
                warm_mesh(alternate);
            }

            const bool opaque = pass_of(m) == Pass::Opaque;
            const bool cutout = m.blend == Blend3D::Mask;
            if (taa && (!opaque || custom)) {
                pipeline(hdr_format, 1, !m.double_sided, m.wireframe ? Pass::ReactiveWire : Pass::Reactive, false,
                         nullptr, false, draw.skinned);
            }

            // Warm the retained variants too. Capacity conflicts can still select the ordinary
            // variants at render time; preparing both avoids a first-visible-frame compile.
            const auto* source = scenes[index];
            const bool direct = !draw.batch && !source->instances_exposed() && !source->lod.enabled &&
                                source->debug.retain_scene_instances && source->draws().size() >= 32 &&
                                source->instances().size() >= 256;
            // (Under TAA too, for the draws whose passes have indexed velocity variants: taa_retainable.)
            const GpuSurfaceShader3D* moving = m.surface.backend() ? pass_surface(m) : nullptr;
            const bool taa_retains =
                _taa_retained_available && !(mesh && mesh->dynamic) && !(moving && moving->offsets());
            if (_retained_enabled && (draw.batch || direct) && (!taa || taa_retains) && !draw.skinned && !custom &&
                !scenes[0]->lod.occlusion.enabled && (m.blend == Blend3D::Opaque || m.blend == Blend3D::Mask)) {
                auto retained = request;
                retained.indexed = true;
                warm_mesh(retained);
                if (direct && scene.debug.cache_draw_commands && _draw_materials_available && !m.unlit &&
                    !m.wireframe) {
                    auto materials = retained;
                    materials.materials = true;
                    warm_mesh(materials);
                }
                if (index == 0 && view->_pick)
                    pipeline(pick_format, 1, !m.double_sided, Pass::Pick, cutout, nullptr, false, false, false, false,
                             Unlit::Off, true);
                if (index == 0 && _ao_available && (view->_post.filter || ao || contact || soft))
                    pipeline(ao_normal_format, 1, !m.double_sided, Pass::Prepass, cutout, nullptr, false, false, false,
                             false, Unlit::Off, true);
            }
            if (index == 0 && (shadows || (lights_on && (spot_shadows || point_shadows || moon_shadow))) && opaque &&
                m.casts_shadow) {
                const bool local = lights_on && (spot_shadows || point_shadows || moon_shadow);
                const auto* surface = m.surface.backend() ? pass_surface(m) : nullptr;
                if (shadows)
                    pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, !m.double_sided,
                             surface ? Pass::Shadow : stock_sun_pass(draw.skinned, draw.clip), cutout, nullptr, false,
                             draw.skinned, false, false, Unlit::Off, false, surface);
                if (local)
                    pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, !m.double_sided, Pass::Shadow, cutout, nullptr, false,
                             draw.skinned);
                if (local && !draw.skinned && !cutout && mesh->has_shadow_mesh() && !surface)
                    pipeline(SDL_GPU_TEXTUREFORMAT_INVALID, 1, !m.double_sided, Pass::Shadow, false, nullptr, false,
                             false, false, false, Unlit::Off, false, nullptr, true);
            }
            if (index == 0 && view->_pick && (opaque || m.blend == Blend3D::Alpha)) {
                pipeline(pick_format, 1, !m.double_sided, Pass::Pick, cutout, nullptr, false, draw.skinned);
            }
            if (draw.skinned && opaque && !custom && (view->_post.filter || ao || contact || taa || soft) &&
                _ao_available) {
                // The pre-pass's skinned variants: with the velocity when temporal anti-aliasing has a pre-pass, plain
                // else.
                if (taa) {
                    if (!main_velocity) {
                        velocity_pipeline(_ao_depth_format, !m.double_sided, cutout, true);
                        if (index == 1) {
                            velocity_pipeline(_depth_format, !m.double_sided, cutout, true);
                        }
                    }
                } else if (index == 0) {
                    pipeline(ao_normal_format, 1, !m.double_sided, Pass::Prepass, cutout, nullptr, false, true);
                }
            }
        }
    }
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
