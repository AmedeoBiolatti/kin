#pragma once
// The SDL_GPU backend's 3D part (IRendererBackend3D), made the first time a
// Renderer3D asks for it. It shares the 2D backend's device, pipeline cache
// and frame: a view is rendered in the frame's command buffer between the 2D
// draws around it. Experimental: see docs/3d_plan.md.
#include "../../render3d/frame_recipe3d.hpp"
#include "gi_emitters3d.hpp"
#include "gpu_area_lights3d.hpp"
#include "gpu_buffer.hpp"
#include "gpu_light_grid3d.hpp"
#include "gpu_mesh_pool.hpp"
#include "gpu_portal_sun3d.hpp"
#include "gpu_post3d.hpp"
#include "gpu_shader.hpp"
#include "gpu_texture.hpp"
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
#include "gpu_native_ray_scene.hpp"
#endif

#include <SDL3/SDL.h>
#include <array>
#include <chrono>
#include <deque>
#include <kin/render3d/backend3d.hpp>
#include <kin/render3d/baked_lighting3d.hpp>
#include <kin/render3d/local_lights3d.hpp>
#include <kin/render3d/shadow_cascades3d.hpp>
#include <kin/render3d/skeleton3d.hpp>
#include <kin/renderer/resource_graph.hpp>
#include <kin/renderer/shader_reflect.hpp>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace kin {
class GpuRenderer2DBackend;
class JobSystem;
} // namespace kin

namespace kin::gpu {

struct GpuPipelineKey;
class GpuDevice;
class GpuDataBuffer;
class GpuParticles3D final : public IGpuParticleBackend3D {
public:
    // The births of the last lifetimes (when, how many): the newest slots of the ring that may hold a particle. The
    // rest are dead, whatever the capacity.
    std::deque<std::pair<f64, u64>> recent;
    f64 clock = 0.0;
    u32 live_slots() const {
        u64 n = 0;
        for (const auto& [when, births] : recent)
            n += births;
        return static_cast<u32>(std::min<u64>(n, desc.max_particles));
    }
    ParticleDesc3D desc;
    Vec3f origin{};
    std::shared_ptr<GpuBuffer> state, sprites;
    std::shared_ptr<GpuDataBuffer> order;
    u32 seed = 1, next = 0, epoch = 0;
    u64 birth = 0, revision = 0, serial = 0;
    f64 carry = 0;
    bool initialized = false;
    const ParticleDesc3D& description() const override { return desc; }
    Vec3f centre() const override { return origin; }
};

class GpuTextureBackend;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
class NativeGpuTimer;
struct NativeProbeQueryLog;
#endif

// A view's bounding planes (xyz the normal, inward, length 1; w the offset),
// from its view-projection matrix; an infinite far plane is left out.
// A view's bounding planes: its six (five with no far plane), and a seventh for a camera's clip plane (Camera3D::
// clip_plane: a mirror's or a portal's view culls what is behind it as it culls what is out of view).
struct GpuFrustum {
    std::array<Vec4f, 7> planes{};
    u32 count = 0;
};

// One mesh instance as mesh.vert reads it (std430): 128 bytes.
struct GpuInstance3D {
    f32 model[16];
    f32 normal[12]; // three columns of the normals' matrix, each padded to four (w: the pick id, the DrawClip3D)
    f32 color[4];   // linear, straight alpha
};
static_assert(sizeof(GpuInstance3D) == 128);

class GpuRenderer3D;
class GpuPreparedScene3D final : public IPreparedSceneBackend3D {
public:
    bool valid() const override;
    GpuRenderer3D* owner = nullptr;
    SharedDevice device;
    u64 frame = 0;
    struct Source {
        const Scene3D* scene = nullptr;
        std::weak_ptr<const u64> lifetime;
        u64 identity = 0, revision = 0, pose = 0;
        std::vector<u32> first;
    };
    std::array<Source, 2> sources;
    struct Batch {
        const InstanceBatch3D* batch;
        u64 revision;
    };
    std::vector<Batch> batches;
    std::vector<GpuInstance3D> records;
    std::vector<Vec4f> spheres;
    std::vector<f32> scales;
    std::vector<u32> uploaded_rows, uploaded_local_rows;
    u64 local_upload_generation = 0;
    u64 upload_generation = 0, joints_generation = 0, offsets_generation = 0;
    u32 joint_mask = 0;
    u64 cpu_bytes() const;
};

// Meshes the GPU cuts (MeshOptions3D::clusters, on a device that can) share big buffers, so that one dispatch of the
// cut covers many meshes (a barrier for every buffer bound is what a dispatch a mesh costs: Sponza's hundred meshes
// took a millisecond of it): a chunk is an index buffer holding each of its meshes' indices (the leaves', then every
// other cluster's) and the table of their clusters. Meshes are put in the first chunk with room; a mesh too big for a
// chunk has one of its own. Ranges are not given back when a mesh goes; the chunk is, with its last mesh.
struct GpuClusterChunk {
    explicit GpuClusterChunk(SharedDevice device) : device(std::move(device)) {}
    ~GpuClusterChunk();
    GpuClusterChunk(const GpuClusterChunk&) = delete;
    GpuClusterChunk& operator=(const GpuClusterChunk&) = delete;

    SharedDevice device;
    SDL_GPUBuffer* indices = nullptr;       // INDEX, and storage the cut reads
    SDL_GPUBuffer* table = nullptr;         // GpuCluster each
    u32 index_capacity = 0, index_used = 0; // in indices
    u32 table_capacity = 0, table_used = 0; // in clusters
    u32 id = 0;                             // among the renderer's chunks, for ordering a render's copies
};

// A mesh's buffers. Games may keep meshes past the renderer (in scenes that
// outlive it): like textures they hold the device's shared handle, and skip
// the release once it is gone.
// A mesh with morph targets, blended on the GPU (morph_blend.comp): its vertices at rest (GpuMeshVertex, 15 words each)
// and every target's offsets (6 floats a vertex, target after target), shared by the mesh's copies.
struct GpuMorphSource {
    GpuBuffer base, deltas;
    u32 vertices = 0, targets = 0;
    bool normals = false; // a target moves normals
};

class GpuMesh3D final : public IMeshBackend3D {
public:
    explicit GpuMesh3D(SharedDevice device) : device(std::move(device)) {}
    ~GpuMesh3D() override;
    GpuMesh3D(const GpuMesh3D&) = delete;
    GpuMesh3D& operator=(const GpuMesh3D&) = delete;

    SharedDevice device;
    SDL_GPUBuffer* vertices = nullptr;
    // Optional immutable position-only topology for stock opaque local shadows.
    GpuBuffer shadow_vertices, shadow_indices;
    // Optional LOD0 triangle order for stock directional shadows, addressing the original vertices.
    GpuBuffer sun_indices;
    GpuMeshBufferAllocation shadow_allocation;
    bool has_shadow_mesh() const { return shadow_allocation || (shadow_vertices && shadow_indices); }
    SDL_GPUBuffer* shadow_vertex_buffer() const {
        return shadow_allocation ? shadow_allocation.vertices.page->buffer : shadow_vertices.handle();
    }
    SDL_GPUBuffer* shadow_index_buffer() const {
        return shadow_allocation ? shadow_allocation.indices.page->buffer : shadow_indices.handle();
    }
    u32 vertex_offset = 0, index_offset = 0; // byte offsets for small static meshes in shared pages
    std::shared_ptr<GpuMeshBufferPool> buffer_pool;
    GpuMeshBufferAllocation allocation;
    // With a skin (MeshData3D::skin; never together with levels or clusters): the second vertex buffer (GpuSkinVertex),
    // and the sphere each joint's vertices stay within, for the culling of posed copies (render3d/skeleton3d.hpp).
    SDL_GPUBuffer* skin = nullptr;
    std::vector<SkinBound3D> skin_bounds;
    // With lightmap UVs (MeshData3D::lightmap_uv; never with levels, clusters, a skin or morph targets): the second
    // vertex buffer of the lightmapped variants (two floats a vertex).
    SDL_GPUBuffer* lightmap_uv = nullptr;
    SDL_GPUBuffer* indices =
        nullptr; // the chunk's, when `chunk` is set (then levels[].first_index counts from the mesh's range in it)
    u32 index_count = 0; // level 0's
    // The levels of detail (render3d/mesh_lod3d.hpp): each a run of the one index buffer, over the one vertex
    // buffer. At least one: level 0, the mesh itself.
    struct Level {
        u32 first_index = 0;
        u32 index_count = 0;
        f32 error = 0.0f;
    };
    std::vector<Level> levels;
    // With MeshOptions3D::clusters: the hierarchy (on the CPU), whose leaves are `levels[0]`.
    std::shared_ptr<const MeshClusters3D> clusters;
    // And, where the device can cut in compute (RendererCapabilities3D::gpu_driven_clusters): the chunk holding its
    // indices (the leaves', then those of every other cluster, in cluster order, so that every cluster's triangles
    // are at its GpuCluster::first_index) and its clusters' table from `table_first`.
    std::shared_ptr<GpuClusterChunk> chunk;
    u32 table_first = 0;
    u64 serial = 0; // unique for the renderer's life: the shadow cache's name for the mesh (a pointer can be reused)
    // A mesh with morph targets (MeshData3D::morph_targets): its own vertex buffer, rewritten by update_mesh_vertices,
    // and how many times it has been (the shadow caches' key for its shape).
    bool dynamic = false;
    bool constant_vertex_alpha = false; // all uploaded LOD vertices share alpha; immutable meshes only use the proof
    u32 vertex_count = 0;
    u64 content = 0;
    std::shared_ptr<const GpuMorphSource> morph; // set where the GPU blends (else the CPU does, update_mesh_vertices)
    // With `morph`: the vertices as they were before this frame's first blend (the velocity pre-pass's previous
    // positions: prepass_velocity_morph.vert), and the frame (GpuRenderer2DBackend's serial) of the last blend.
    SDL_GPUBuffer* previous = nullptr;
    u64 blended_frame = 0;
    // Where global illumination can be had: the box of each run of gi_run_triangles of level 0's triangles (the mesh's
    // space, at rest), so that the GI scene's voxelizer takes only the runs that reach where it changed.
    std::vector<Bounds3D> gi_runs;
    std::vector<f32> gi_run_edges; // and the longest edge of each run's triangles: how many threads each is worth
    // And level 0's triangles (three corners each, the mesh's space): the area lights' shadows (gpu_area_lights3d.hpp).
    std::vector<Vec3f> gi_triangles;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    bool native_uniform_colour = false;
    struct NativeSkin {
        std::array<u8, 4> joints, weights;
    };
    std::vector<NativeSkin> native_skin; // level-zero triangle order, quantised like the raster stream
    struct NativeVertex {
        Vec2f uv;
        Vec3f normal;
    };
    static_assert(sizeof(NativeVertex) == 5 * sizeof(float));
    std::vector<NativeVertex> native_vertices; // triangle order, only on texture-capable ray devices
#endif
};
constexpr u32 gi_run_triangles = 64;
// The GI scene's emitters: an emissive voxel holds its colour and, in its alpha (half float: whole numbers to 2048
// exact), its emitter's number, whose strength the GI's light takes each render from a list.
// The GI's sun map: its side, and its slot in the local shadow cache (after the local lights' and the moon's).
constexpr u32 gi_sun_map_side = 4096;
constexpr u32 gi_sun_cache = max_local_shadow_layers + max_shadow_cascades;
constexpr u32 portal_lamp_cache = gi_sun_cache + 1 + 2 * max_portal_sun_maps;

// A cluster as the GPU cut reads it (cluster_cull.comp's Cluster, std430): 80 bytes.
struct GpuCluster {
    f32 center[3], radius;
    f32 parent_center[3], parent_radius;
    f32 cull_center[3], cull_radius;
    f32 error, parent_error, unused0, unused1;
    u32 first_index, triangle_count, depth, parent_depth;
};
static_assert(sizeof(GpuCluster) == 80);

// An environment (render3d/environment3d.hpp): the picture with its mips, and
// the copies filtered from it by the first render that uses it.
class GpuEnvironment3D final : public IEnvironmentBackend3D {
public:
    GpuTexture source;     // the picture, mipmapped
    GpuTexture specular;   // equirectangular, a level a roughness (0 to 1)
    GpuTexture irradiance; // equirectangular, small: what a diffuse surface facing each way receives
    u32 levels = 1;
    bool filtered = false;
    u64 generation = 0; // counts the filterings (the reflection array copies the specular again when it changes)
};

// Baked lighting (render3d/baked_lighting3d.hpp; Scene3D::baked_lighting): the lightmaps' pages (an RGBA16F array,
// every page in the corner of a layer as large as the largest), each placement's two vec4s as the lightmapped variants
// read them (scale and offset onto its layer; the layer, -1 for none), and the probes (an RGBA16F volume: red's,
// green's, blue's, then their visibility's three grids along z; a black 1 x 1 x 6 one without).
class GpuBakedLighting3D final : public IBakedLightingBackend3D {
public:
    GpuTexture pages;
    GpuTexture probes;
    GpuBuffer placements;
    Bounds3D probe_area{};
    u32 probe_depth = 0; // probes along z (0: none)
};

// A reflection probe's picture (render3d/reflection_probes3d.hpp): the view it is captured with (square, 90 degrees,
// float), its six faces, and the panorama made of them, mipmapped, as an environment's picture is. The renderer
// filters the panorama into a layer of its reflection array (GpuRenderer3D::prepare_reflections).
class GpuReflectionCapture3D final : public IReflectionCaptureBackend3D {
public:
    u64 generation() const override { return captured; }
    std::shared_ptr<IViewBackend3D> view;
    GpuTexture faces;  // 6 layers, the views' float pictures
    GpuTexture source; // the panorama, 4 x 2 faces' sides, mipmapped
    u32 side = 0;
    u64 captured = 0;           // captures so far
    u64 last_whole_capture = 0; // a full recapture invalidates temporal reflections
};

// A material's own fragment shader (Material3D::shader).
class GpuMaterialShader3D final : public IMaterialShaderBackend3D {
public:
    GpuShader shader;
    SharedDevice device;
    std::vector<ShaderResourceInfo> textures, buffers;
    // It reads baked lighting (made with KIN_BAKED_LIGHT: the bake's pages at 12 and probes at 13), its own extra
    // inputs from `first_input` (12 without; 14 with).
    bool baked = false;
    u32 first_input = 12;
    bool valid() const override { return bool(shader); }
};
// A material's surface shader (Material3D::surface): its variants, in SurfaceVariant3D's order, each standing for the
// stock mesh fragment shader of the same defines (mesh.frag ... mesh_velocity_light_fog.frag) with its layout.
class GpuSurfaceShader3D final : public ISurfaceShaderBackend3D {
public:
    std::array<GpuShader, surface_variant_count3d> variants;
    SharedDevice device;
    // Its variants (but the cut-outs) sample Material3D::graph_maps, the sampler after the stock layout's (made from
    // kin_material.inc.glsl since graph maps; older SPIR-V has the stock layout as it was).
    bool graph_maps = false;
    // Its fog variants sample the fog volume's sums (uFogVolume, after the graph maps; made since volumetric fog): the
    // plain ones', and the light ones' (none: SDL_GPU's 16 samplers are the stock light layout's and the graph maps).
    bool fog_volume = false, fog_volume_lit = false;
    // Its lit variants' material block has subsurface scattering's fields after the parameters (made since them): its
    // materials can scatter (Material3D::subsurface); older SPIR-V's are drawn without the spread.
    bool subsurface = false;
    bool valid() const override {
        for (u32 i = 0; i < surface_required_variants3d; ++i)
            if (!variants[i])
                return false;
        return true;
    }
    // Its merged draws' variants (mesh_material.frag's): optional; without them its draws are not merged. (Nor are
    // they where it moves its vertices: mesh_material.vert has no offset.)
    bool merges() const {
        for (u32 i = surface_required_variants3d; i < surface_mask_variant3d; ++i)
            if (!variants[i])
                return false;
        return !offsets();
    }
    // Its vertex variants (a surface with an offset: World Position Offset): optional, all or none.
    bool offsets() const {
        for (u32 i = surface_vertex_variant3d; i < surface_baked_variant3d; ++i)
            if (!variants[i])
                return false;
        return true;
    }
    SDL_GPUShader* vertex(SurfaceVariant3D v) const { return variants[u32(v)].handle(); }
    // Its cut-outs' variants (a surface defining kin_surface_alpha): optional; without them its cut-outs in the
    // shadow, occluder, pick, pre- and visibility passes follow the base map's alpha.
    bool masks() const {
        for (u32 i = surface_mask_variant3d; i < surface_vertex_variant3d; ++i)
            if (!variants[i])
                return false;
        return true;
    }
    SDL_GPUShader* mask(SurfaceVariant3D v) const { return variants[u32(v)].handle(); }
    // Baked lighting's variants (optional): the probes' (velocity too where `velocity`), and the lightmaps'.
    bool bakes(bool velocity) const {
        return variants[u32(SurfaceVariant3D::Baked)] && variants[u32(SurfaceVariant3D::BakedFog)] &&
               (!velocity ||
                (variants[u32(SurfaceVariant3D::VelocityBaked)] && variants[u32(SurfaceVariant3D::VelocityBakedFog)]));
    }
    // Said once: a bake was drawn without it reading it (a graph cooked without baked lighting's variants).
    mutable bool warned_bake = false;
};
class GpuMaterialInputs3D final : public IMaterialInputsBackend3D {
public:
    SharedDevice device;
    std::shared_ptr<GpuMaterialShader3D> shader;
    std::vector<Texture> input_textures;
    std::vector<DataBuffer> input_buffers;
    mutable u64 validation_epoch = 0, signature = 0;
    bool valid() const override { return device && *device && shader && shader->valid(); }
    std::span<const Texture> textures() const override { return input_textures; }
    std::span<const DataBuffer> buffers() const override { return input_buffers; }
};

// Where last frame's copies were, for the velocity of this frame's (Scene3D::taa):
// the matrices of every copy of the scene, kept by group (a mesh in a scene), and
// those with a MeshInstance3D::id by that id.
struct GpuCopyHistory {
    struct Span {
        u64 key;
        u32 first, count;       // a group's first matrix and how many
        u32 effect_first = ~0u; // transparent appearances only
    };
    std::vector<Span> groups;         // by key
    std::unordered_map<u64, u32> ids; // a mesh's copy by id: its matrix
    std::vector<Mat4f> matrices;
    std::vector<u64> effects; // transparent appearance, by the same matched copy
    // Skinned copies: the frame's joint matrices (the scene's, then the overlay's) and, by the same place as
    // `matrices`, where each copy's start in them (~0 for a copy that is not skinned). Empty in a frame with no skinned
    // copy.
    std::vector<Mat4f> joints;
    std::vector<u32> joint_first;
    u64 grouping = 0; // match_copies' groups it was made with (GpuRenderer3D::_taa_grouping; 0: not whole)
};

// A copy of a view's adapted exposure on its way back from the GPU (Renderer3D::exposure): a small transfer buffer the
// frame's commands download into, and the fence that says that frame is done (submitted right after it).
struct GpuSharedFence {
    SharedDevice device;
    SDL_GPUFence* fence = nullptr;
    GpuSharedFence(SharedDevice device, SDL_GPUFence* fence) : device(std::move(device)), fence(fence) {}
    GpuSharedFence(const GpuSharedFence&) = delete;
    GpuSharedFence& operator=(const GpuSharedFence&) = delete;
    ~GpuSharedFence(); // waits for it first: a fence is never released unsignalled
    bool signaled() const;
};
// GI tracks the receiving region of each link, including the last frame in which it was still present.
struct PortalLampRegion {
    Vec3f centre{};
    f32 reach = 0;
    u64 key = 0;
};
using PortalLampRegions = std::array<PortalLampRegion, max_portal_sun_maps>;

class GpuView3D final : public IViewBackend3D {
public:
    Texture texture() const override;
    Vec2i size() const override { return _output_size.x > 0 ? _output_size : _size; }
    u32 samples() const override { return _samples; }
    void reset_history() override {
        _taa_reset_asked = true;
        _dof_focus_valid = false;
        _occ_reset = true;
        _post._exposure_valid = false;
        _fog_volume_valid = false;
        _clouds_valid = false;
        _ssr_seen = false;
    }
    Vec2i render_size() const override { return upscaled() ? size() : extent(); }
    Vec2i render_resolution() const override { return extent(); }
    ViewOptions3D options() const override { return _options; }
    bool set_render_size(Vec2i size) override {
        if (upscaled() && size.x > 0 && size.y > 0)
            return false;
        _extent = size.x > 0 && size.y > 0 ? Vec2i{std::min(size.x, _size.x), std::min(size.y, _size.y)} : Vec2i{};
        return true;
    }

private:
    friend class GpuRenderer3D;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    std::unique_ptr<NativeRayScene> _ray_scene;
    std::shared_ptr<NativeRayScene> _reflection_scene;
    GpuTexture _glossy_material;
    std::shared_ptr<GpuBuffer> _glossy_current, _glossy_previous;
    u64 _glossy_serial = 0;
    Vec2f _glossy_jitter{};
    Vec3f _glossy_eye{}, _glossy_forward{};
    u64 _glossy_key = 0;
    GpuTexture _ray_visibility;
    u64 _ray_budget = 0;
    bool _ray_fast_build = false;
    std::shared_ptr<NativeGpuTimer> _gpu_timer;
    std::shared_ptr<NativeProbeQueryLog> _gi_query_log;
    u64 _gpu_render_serial = 0;
#endif
    // What a render fills, from the top-left (set_render_size): the whole when unset.
    Vec2i extent() const { return _extent.x > 0 ? _extent : _size; }
    bool upscaled() const { return _options.render_scale < 1.0f; }
    Vec2i _extent{};
    Vec2i _output_size{}; // logical/display extent; _size and the screen-space inputs stay at shading resolution
    // Scene3D::time of its frame and of the frame before (a moving surface's previous position, for the velocity).
    f32 _offset_clock[2] = {0.0f, 0.0f};
    bool _offset_clock_seen = false;
    detail::FramePlan3D _frame_plan;
    Vec2i _size{};
    u32 _samples = 1; // as made: what the device has for the format
    ViewOptions3D _options{};
    u64 _taa_material_inputs = 0;
    bool _hdr = false;                                                   // drawn in float, then out through view_output
    SDL_GPUTextureFormat _format = SDL_GPU_TEXTUREFORMAT_INVALID;        // the scene's colour (float when HDR)
    SDL_GPUTextureFormat _output_format = SDL_GPU_TEXTUREFORMAT_INVALID; // the 2D pipeline's, followed
    GpuTexture _colour; // multisampled; empty with one sample (drawn into the resolved one)
    GpuTexture _depth;
    GpuTexture _scene; // HDR: the resolved float picture
    // Screen-space reflections (ssr_trace): the half-size grid's results (three words a texel), then the previous
    // frame's picture as a pyramid (ssr_pyramid: two words a texel, half size down), and the camera it was seen
    // with (unjittered); `_ssr_seen` when the pyramid holds one.
    std::shared_ptr<GpuBuffer> _ssr_buffer;
    Mat4f _ssr_prior{};
    f32 _ssr_prior_y = 1.0f; // its projection's [1][1] (how wide a world unit shows at a depth)
    Vec2i _ssr_prior_grid{}; // the pyramid's level 0 (the half-size grid of the part rendered then)
    u32 _features_off = 0, _features_off_for = 0; // unused_shader_features: the last answer and its renders in a row
    u32 _ssr_prior_levels = 0;
    bool _ssr_seen = false;
    GpuPostView3D _post;
    GpuTexture _pick, _pick_depth; // with ViewOptions3D::pick: position and id a pixel
    bool _pick_valid =
        false; // a render has written _pick since it was made (a new target holds whatever the memory did)
    // With Scene3D::ambient_occlusion, made by the first render that asks:
    // the pre-pass's depth and normals (one sample, whatever the view's), and
    // the occlusion (raw, blurred across, blurred down: RG8, the view's size or half).
    GpuTexture _ao_chain; // the linear depth chain of the occlusion (R32F, 5 levels), rebuilt each render that uses it;
                          // goes with _ao_depth
    GpuTexture _ao_depth, _ao_normals, _ao_raw,
        _ao_across;                   // the occlusion's result is in _ao_raw (the blur ends back in it)
    GpuTexture _ao_upsampled;         // half-size AO reconstructed against full-size depth/normals; RG8
    bool _ao_upsampled_ready = false; // written by this render, never a previous mode/frame
    // With Scene3D::contact_shadows, the same way (the pre-pass's depth and
    // normals are shared): the march, blurred across, blurred down; R8, the view's size.
    GpuTexture _contact_raw, _contact_across; // and the contact shadows' in _contact_raw
    // With Fog3D::sun_shadows: the share of the fog's air the sun reaches along each ray (fog_sun.comp), RGBA16F at
    // half the view's size; made by the first render that asks, dropped by the first that does not.
    GpuTexture _fog_sun;
    // With Fog3D::volumetric: the lights' light in the fog's air, a cell each (fog_volume.comp, RGBA16F volumes: this
    // frame's and the last's, swapped each render), and its sums along the rays (fog_volume_integrate.comp); made by
    // the first render that asks, dropped by the first that does not. What the last frame's volume was made with, to
    // read it where a cell was then: the camera's world to clip (unjittered), eye and forward, and the volume's shape.
    std::array<GpuTexture, 2> _fog_volume;
    GpuTexture _fog_volume_sum;
    // Per column of its cells, the view depth they are lit to (fog_volume_depth.comp: the tile's farthest surface, then
    // its 3 x 3 neighbourhood's), R32F.
    std::array<GpuTexture, 2> _fog_volume_reach;
    ShadowSlots3D _portal_lamp_slots; // ranks within the spare spot slots of this view
    // Unlike a GI region, a fog beam can lose just one of several lamps at the same opening.
    struct FogLamp {
        u64 key;    // light parameters and link poses
        u64 source; // PortalLamp::key, stable when the lamp moves or turns
        GridLight image;
    };
    std::array<FogLamp, max_spot_lights> _fog_lamps{};
    u32 _fog_lamp_count = 0;
    std::array<std::array<u64, 2>, max_spot_shadow_maps> _fog_lamp_shadows{}; // receiver and source revisions
    u32 _fog_volume_written = 0; // the one of _fog_volume the last render wrote
    bool _fog_volume_valid = false;
    Mat4f _fog_volume_previous{};
    Vec3f _fog_volume_eye{}, _fog_volume_forward{};
    f32 _fog_volume_depth = 0.0f;
    std::array<u32, 3> _fog_volume_cells{}; // across, down, slices
    u32 _fog_volume_frame = 0;              // the point within each cell moves each render
    // With Scene3D::clouds: this frame's walk through the cloud layer (clouds_trace.comp: RGBA16F light and share
    // behind, R32F distance, at Clouds3D::resolution of the view) and the blend of the frames (clouds_resolve.comp,
    // this render's and the last's, swapped each render); made by the first render that asks, dropped by the first
    // that does not. What the last blend was made with, to read it where its clouds were then.
    GpuTexture _clouds_raw, _clouds_raw_distance;
    std::array<GpuTexture, 2> _clouds, _clouds_distance;
    u32 _clouds_written = 0; // the one of _clouds the last render wrote
    bool _clouds_valid = false;
    Mat4f _clouds_previous{};
    Vec3f _clouds_eye{}, _clouds_forward{};
    u32 _clouds_frame = 0; // the walk's start moves each render
    // Clouds3D::shadows: the map of the sun's light through the layer round the camera (cloud_shadow.comp, RGBA16F, r
    // used), and its share on what the pre-pass drew with the contact shadows' (R8, the view's size).
    GpuTexture _cloud_shadow, _cloud_screen;
    // With Scene3D::taa, made by the first render that asks and dropped by the
    // first that does not: one-sample depth for the main pass (the view's own
    // may be multisampled), the 8-bit view's float picture before the resolve
    // (an HDR view draws into _scene), the history (this frame's resolve and the
    // one before, swapped each frame) and the sharpened result.
    GpuTexture _taa_depth, _taa_in, _taa_sharp;
    GpuTexture _taa_motion; // the last frame's pre-pass normals and velocity (swapped with _ao_normals each frame)
    std::array<GpuTexture, 2> _taa_history;
    std::array<GpuTexture, 2> _taa_confidence; // scaled views only: local history age (R16F)
    // The velocities the resolve took (the nearest surface's round each pixel; two halves in R32_UINT, their lowest
    // bits holding how recently the depth bent there, for the sharpening), this frame's and the last, read and written
    // as the history is: the next frame compares its own with them.
    std::array<GpuTexture, 2> _taa_dilated;
    u32 _taa_read = 0;       // which of the two holds the last frame
    u32 _taa_frame = 0;      // frames drawn with it, for the jitter
    u32 _taa_held = 0;       // frames the history holds since it was last reset (a still pixel's weight)
    bool _taa_valid = false; // the history holds a picture to blend
    u64 _taa_coverage_key = 0;
    u64 _taa_shadow_revision = 0;
    bool _taa_reactive = false;        // the last motion buffer includes transient coverage
    bool _taa_reset_asked = false;     // View3D::reset_history()
    bool _taa_ortho = false;           // the camera's kind when it was made
    std::array<Mat4f, 2> _taa_prior{}; // the scene's and the overlay's view-projections last frame (no jitter)
    // With MotionBlur3D (made by the first render that asks): each pixel's smear and distance, the longest smear a tile
    // and round each tile (two tile-sized targets), and the blurred picture; all RGBA16F. Scene3D::time at the last
    // blurred render (MotionBlur3D::target_fps' step).
    GpuTexture _blur_prepared, _blur_result;
    std::array<GpuTexture, 2> _blur_tiles;
    f32 _blur_time = 0.0f;
    bool _blur_time_seen = false;
    // With DepthOfField3D (made by the first render that asks): the half-size picture with each texel's blur radius and
    // distance, the gather's result with how wide the blur reaching each texel was, the widest near blur a tile and as
    // spread round, and the full-size result (all RGBA16F); with autofocus the focus (1 x 1: this render's and the
    // last, swapped), whether it holds one, and Scene3D::time at the last render (the easing's step).
    GpuTexture _dof_half, _dof_half_blur, _dof_blurred, _dof_reach, _dof_result;
    std::array<GpuTexture, 2> _dof_tiles;
    std::array<GpuTexture, 2> _dof_focus;
    u32 _dof_focus_read = 0;
    bool _dof_focus_valid = false;
    f32 _dof_time = 0.0f;
    bool _dof_time_seen = false;
    std::chrono::steady_clock::time_point _dof_wall{}; // (when Scene3D::time does not move: the wall clock's step)
    // With subsurface scattering (Material3D::subsurface; made by the first render that asks): the subsurface pass's
    // light (rgb, the profile's number + 1 in alpha) and its spread (subsurface_scatter.comp), RGBA16F, the shading
    // size.
    GpuTexture _sss_light, _sss_scattered;
    GpuCopyHistory _taa_last, _taa_now;
    struct ParticleHistory {
        u64 source = 0, id = 0, look = 0;
        ParticleQuad3D quad;
        Vec3f centre;
        LinearRgb colour;
        f32 alpha = 0, frame = 0;
    };
    std::vector<ParticleHistory> _taa_particles;
    struct GpuParticleHistory {
        std::weak_ptr<GpuParticles3D> source;
        std::shared_ptr<GpuDataBuffer> samples;
        Camera3D camera;
        u64 texture_key = 0;
        bool valid = false;
    };
    std::vector<std::shared_ptr<GpuParticleHistory>> _taa_gpu_particles;
    std::shared_ptr<GpuTextureBackend> _resolved; // what 2D draws sample
    // With Lod3D::occlusion (made by the first render that asks): the depth pyramid (level 0 a quarter of the view's
    // size, each next half of the one before; `_hiz_levels` of them), the depth it is built from when no pre-pass makes
    // one, and the history of which clusters showed last frame (a word each, in two buffers swapped each render; the
    // draws' places in it are `_occ_layout`).
    static constexpr u32 max_hiz_levels = 12;
    std::array<GpuTexture, max_hiz_levels> _hiz;
    u32 _hiz_levels = 0;
    GpuTexture _occ_depth;
    struct OccRegion {
        u32 scene = 0, draw = 0;
        u64 mesh = 0; // GpuMesh3D::serial: not the address, which a mesh made after another was freed may share
        u32 copies = 0, per_copy = 0;
        bool operator==(const OccRegion&) const = default;
    };
    std::array<std::shared_ptr<GpuBuffer>, 2> _occ_history;
    u32 _occ_read = 0;
    u32 _occ_words = 0; // clusters the history covers
    std::vector<OccRegion> _occ_layout;
    bool _occ_reset = true; // View3D::reset_history(), a resize: the history is dropped
    // With Scene3D::global_illumination (G5; gpu_gi3d.cpp), made by the first render that asks. The GI scene: its
    // voxels' distances (R16F), colours and normals (RGBA8), emission (RGBA16F) and light (the lit scene: RGBA16F, each
    // side's), each level's window stacked along z and stored wrapped round; the build's two words a voxel (the owners
    // and the faces' ways, then the flood's seeds); a window's size, the levels, the first level's voxel side, each
    // window's first voxel, the key of the settings a whole build was made for, and the last render's copies (a hash
    // and a box each, by hash), from which what changed is found. The blocks made this render (the lit scene lights
    // them at once; each a stored x, y and z in a byte each, the level in the top byte) and the boxes whose distances
    // it wrote (a level, then a box of window blocks: the probes near them are placed again); the renders so far (the
    // lit scene's turn). The probes (G5b): their atlases (irradiance RGBA16F, 8 x 8 a probe; moments RG16F, 16 x 16;
    // data RGBA16F, one a probe: offset and state), stacked by level; the rays of a batch and the lists the passes
    // read; a window's counts, the spacing in voxels, the levels, each window's first probe, those waiting to be traced
    // first, the next in turn, the updates so far (the rays' turn) and whether their light is shown.
    struct Gi {
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
        std::shared_ptr<NativeRayScene> ray_scene;
        u64 ray_budget = 0;
        bool ray_selected = false;
        bool adaptive_on = false;
        u32 adaptive_epoch = 0, adaptive_offset = 0, adaptive_count = 0;
        u64 adaptive_key = 0;
        bool sun_history_valid = false;
        LinearRgb previous_sun{};
        Vec3f sun_direction_anchor{}; // unit direction at the last history change
        struct LightHistory {
            f32 prior = 0;
            std::array<u32, max_gi_levels> slots{}; // round-robin slots since the last change
        };
        LightHistory sun_history, emission_history;
#endif
        GpuTexture distance, subcells, albedo, normal, emission, radiance, radiance_back;
        std::shared_ptr<GpuBuffer> owners, seeds;
        std::array<u32, 3> size{};
        u32 levels = 0;
        f32 cell = 0.0f;
        std::array<std::array<i32, 3>, max_gi_levels> origin{};
        struct LevelJob {
            u32 job, copy_first, copies, item_first, pair_first, pairs;
            u32 lanes = 0; // each triangle's threads, as a power of two (gi_lanes)
            u32 spans = 0; // while the list is made: its pairs' spans, `pair_first` the first
        };
        // One predicted slab. Keep indices only: draw pointers, joint offsets and the renderer's upload
        // buffers belong to the current submission. An empty work list remembers a search with no runs.
        struct PreparedSlab {
            decltype(origin) target;
            struct SelectedCopy {
                std::size_t index;
                u32 job;
            };
            std::vector<SelectedCopy> selected;
            std::vector<LevelJob> jobs;
            std::vector<u32> work; // dirty bits followed by (copy, run) pairs, ready for upload
            u64 triangles = 0;
        };
        std::optional<PreparedSlab> prepared;
        u64 key = 0;
        bool valid = false;                               // the textures hold a built scene
        std::vector<std::pair<u64, Bounds3D>> copy_order; // the copies' hashes and boxes, as submitted
        // A direct draw whose copies all reached the GI area can reuse its range in copy_order.
        struct StaticDraw {
            u64 revision = 0;
            std::size_t first = 0;
            std::array<u64, 2> versions{};
            std::array<ScaleMode, 2> scales{};
            u64 emitter = 0; // an emissive one's key among the emitters, and its strength
            Vec4f gain{};
        };
        u64 draw_scene = 0;
        std::vector<StaticDraw> static_draws;
        // The renderer's lists of draws and copies (_gi_jobs, _gi_copy_refs) as this view's last render left them.
        // While they are still this view's and the scene's draws are not edited, only the draws that change without an
        // edit (batches, skinned and dynamic meshes, surfaces: `awake`) are taken in again, in place. Of all the others
        // only what may change under them is looked at, once each: their maps' contents and their emitters' numbers.
        struct KeptLists {
            struct Awake {
                u32 draw, job, first, copies; // `first`: of its copies
            };
            struct Map {
                const GpuTextureBackend* texture; // (held by the scene's draws, unedited)
                u64 version;
                ScaleMode scale;
            };
            struct Emitter {
                u32 draw, number; // the first draw that has it
                u64 key;
                Vec4f strength;
            };
            u64 serial = 0;       // _gi_lists_serial when they were made, 0: not kept
            u64 revision = 0;     // the scene's draw_revision() in the last render
            u64 emitting_sum = 0; // of the area lights' signature: the kept emissive copies' part
            std::vector<Awake> awake;
            std::vector<Map> maps;
            std::vector<Emitter> emitters;
        } kept_lists;
        std::vector<u32> made;
        std::vector<std::array<i32, 7>> rewritten;
        // The emitters (an emissive draw's material, its strength left out): each one's number (from 1, in the voxels'
        // alpha), its strength this render, and the tick it was last given one (two draws alike but for their strength
        // in one render: the second keeps its strength in its voxels instead).
        GiEmitterNumbers emitters;
        std::array<std::vector<Bounds3D>, max_gi_levels> waiting_changes; // what changed, each level's, not yet made
        std::vector<Bounds3D> last_changes; // what changed in the last render something did, and its tick
        u32 last_change_tick = 0;
        PortalLampRegions lamps{};
        struct LampChange {
            Vec3f centre{};
            f32 reach = 0;
            u32 tick = 0;
            u32 channels = 0; // RGB bits of the beams affected by a moving blocker
        };
        std::array<LampChange, 2 * max_portal_sun_maps> lamp_changes{}; // old and new receiving regions
        u32 ticks = 0;                                                  // renders that had the GI scene
        // Compare each group with its own last significant change, so moving lamps
        // cannot hide a slow change of sunlight or prolong a full lighting check.
        struct LightCheck {
            struct Lamp {
                Vec3f at, way;
                LinearRgb colour;
                f32 radius, size, inner = 0, outer = 0;
            };
            std::array<Vec3f, 2> ways{};        // sun and fill directions
            std::array<LinearRgb, 5> colours{}; // sun, fill, ambient, ground, environment
            std::vector<Lamp> lamps;            // points, then spots
            std::vector<Vec4f> emitters;
            u32 moving = 0; // renders until a large blocker counts as at rest

            struct Sweep {
                u32 wait = 0;                          // renders until every voxel has been relit
                std::array<u32, max_gi_levels> left{}; // probe visits after that

                void begin_frame(u32 per_level, bool relit, bool rested = false);
                void advance(u32 level, u32 visits);
            } full, lamp_only;

            void update(const Lights3D& lights, std::span<const Vec4f> emitting, f32 step, u32 per_level, bool fresh,
                        bool separate_lamps);
        } light_check;
        u64 renders = 0;
        GpuTexture irradiance, moments, probe_data;
        // The probes' light on the view (gi_resolve.comp's; RGBA16F, half its size), and the render before's, which it
        // keeps from (the pairs take turns), with that render's view.
        GpuTexture light, slope, last_light, last_slope;
        GpuTexture raw_coverage;                 // RG16F: visible share and domain/readiness before visibility
        GpuTexture surface_light, surface_slope; // reconstructed receivers; raw light/slope retain temporal history
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
        // surface_light with the light found by short rays (RGBA16F), the rays, and their average (this render's and
        // the one before's take turns), four words a texel.
        GpuTexture near_light;
        std::shared_ptr<GpuBuffer> near_rays, near_current, near_previous;
        u64 near_serial = 0;
        Vec2f near_jitter{};
        bool near_lit = false;
#endif
        GpuTexture coverage; // RGBA16F, half size; window/probe support and directional contact shadow for GTAO
        // Area lights (GlobalIllumination3D::area_lights; gpu_area_lights3d.hpp): the copies' triangles in a hierarchy
        // and the emitters as the shaders read them (made again when the copies change), the GI emitters they light
        // (a flag each), and gi_area.comp's light on the view (RGBA16F, half size: rgb the light, a the coverage).
        std::shared_ptr<GpuBuffer> area_triangles, area_nodes, area_emitters, area_explicit, area_scene;
        u32 area_emitter_count = 0, area_explicit_count = 0, area_copies_at = 0; // (vec4s into area_scene)
        bool area_built = false, area_resolved = false;
        GpuTexture area;
        // Interleaved (area_lights.interleave > 1): the render before's whole (area and area_before take turns), the
        // view it was seen from (without the jitter), and which share is found next (the half's parity, or the
        // quarter's turn: 0 to 3).
        GpuTexture area_before;
        Mat4f area_before_view_projection{};
        Vec3f area_before_eye{}, area_before_forward{};
        bool area_has_before = false;
        u32 area_parity = 0;
        // The texels the fill could not take from the render before, for gi_area.comp to find (two turns: one listed
        // this render, the other cleared for the next).
        std::shared_ptr<GpuBuffer> area_retry_args, area_retry_list;
        u32 area_retry_turn = 0, area_retry_texels = 0, area_retry_tiles = 0;
        // The meshes' hierarchies (made once each) in area_triangles and area_nodes, kept here too: by mesh serial,
        // each one's first triangle and first node; what the buffers hold beyond the meshes still drawn is dropped
        // when it is as much again.
        std::unordered_map<u64, std::array<u32, 2>> area_meshes;
        // Each mesh's occluder past the budget (simplify_area_light_occluder) and whether each occluder closes a volume
        // (area_light_closed), by mesh serial x 16 + its halvings; the halvings the budget asks for now; whether the
        // copies hold an emitter (scanned when they change).
        std::unordered_map<u64, std::vector<Vec3f>> area_occluders;
        std::unordered_map<u64, bool> area_closed;
        u32 area_coarse = 0;
        // The emitters kept as area lights (build_area_light_emitters), made again when an emitting copy changes (its
        // signature: the emitting copies' hashes and the settings that choose them).
        AreaLightEmitters area_lights;
        std::unordered_map<u64, AreaLightPieces> area_pieces; // by mesh serial: area_light_pieces
        u64 area_emitter_signature = 0;
        bool area_scanned = false, area_emitting = false;
        std::vector<f32> area_mesh_triangles, area_mesh_nodes;
        // Copies that have not changed for area_settle renders (and those there at the first) are settled: their
        // triangles, in world space, make one hierarchy (one copy in the copies' hierarchy, made again only when the
        // settled ones change); the others (moving, or new) are copies of their meshes' own. Each copy's (hash's)
        // first tick; the settled ones' signature, where their hierarchy is, and the render the copies last changed.
        std::unordered_map<u64, u32> area_seen;
        // The emitters as the main pass reads them for their reflections (each render: the GI's strengths applied).
        std::vector<f32> area_emitter_data;
        std::shared_ptr<GpuBuffer> area_shading;
        // Each voxel's area light (its front's, before the probes' strength), kept while the epoch stays: the epoch
        // (1 to 1024, in the alpha) moves on when the area lights' scene or the GI emitters' strengths change.
        // A new texture holds whatever its memory did, another view's light and epochs even: `area_unlit` has a bit for
        // each of gi_light's turns whose blocks have not been lit since.
        GpuTexture area_cache;
        u32 area_epoch = 1, area_unlit = 0;
        std::vector<Vec4f> area_strengths;
        u64 area_settled_signature = 0;
        std::array<u32, 2> area_settled_at{};
        Bounds3D area_settled_box{};
        u32 area_settled_triangles = 0, area_moving = 0, area_last_change = 0;
        Vec3f centre{}; // unsnapped camera for continuous clipmap blending
        bool fixed_outer = false;
        Mat4f last_view_projection{};
        Vec3f last_eye{}, last_forward{};
        bool has_last = false;
        std::array<Vec4f, 2> emission_scale{}; // gains on this view's stored lamp groups
        std::shared_ptr<GpuBuffer> rays, place_list, batch_list, light_list;
        std::array<u32, 3> probe_counts{};
        u32 spacing = 0, probe_levels = 0;
        std::array<std::array<i32, 3>, max_gi_levels> probe_origin{};
        std::vector<u32> pending; // probes to trace before the others (a stored index, the level in the top 8 bits)
        std::vector<u8> waiting;  // a probe each (level by level): 1 while it is in `pending`
        std::vector<u32> initial_revisits; // empty-space probe -> receiver to revisit during a fixed grid's first sweep
        bool probes_valid = false;
        std::array<u32, max_gi_levels> next{}; // each level's turn: the probe it updates next
        u64 updates = 0;
        bool lit = false;
    } _gi;
    // Renders since each feature's targets were last used; at GpuRenderer3D::feature_release_frames (120) they are
    // given back (age_targets). Zero while the feature runs, so a feature toggled every other render never lets go.
    u32 _idle_drawn = 0;
    u32 _idle_ao = 0, _idle_contact = 0, _idle_depth = 0, _idle_normals = 0, _idle_taa = 0, _idle_occlusion = 0,
        _idle_gi = 0, _idle_blur = 0, _idle_dof = 0, _idle_glow = 0, _idle_sss = 0;
};

class GpuRenderer3D final : public IRendererBackend3D {
public:
    GpuRenderer3D(GpuRenderer2DBackend& owner, GpuDevice& device);
    ~GpuRenderer3D() override;
    // Called after a frame is submitted: covers pending retired ranges without starting the GPU frame timer early.
    void on_frame_submitted();

    // Whether `device` can draw 3D views (it has a depth format).
    static bool supported(SDL_GPUDevice* device);

    RendererCapabilities3D capabilities() const override { return _capabilities; }
    const char* refusal() const override { return _refusal; }
    std::shared_ptr<IMeshBackend3D> create_mesh(const MeshData3D& data, const MeshLodChain3D* chain,
                                                std::shared_ptr<const MeshClusters3D> clusters) override;
    bool update_mesh_vertices(IMeshBackend3D& mesh, std::span<const MeshVertex3D> vertices) override;
    bool set_morph_weights(IMeshBackend3D& mesh, std::span<const f32> weights) override;
    std::shared_ptr<IMeshBackend3D> copy_mesh(const IMeshBackend3D& mesh) override;
    std::optional<f32> read_exposure(IViewBackend3D& view) override;
    std::shared_ptr<IGpuParticleBackend3D> create_gpu_particles(const ParticleDesc3D&, u32) override;
    bool update_gpu_particles(const std::shared_ptr<IGpuParticleBackend3D>&, const GpuParticleUpdate3D&) override;
    std::shared_ptr<IEnvironmentBackend3D> create_environment(Vec2i size, std::span<const f32> rgb) override;
    std::shared_ptr<IBakedLightingBackend3D> create_baked_lighting(const BakedLightingData3D& baked) override;
    bool read_texture_colors(const Texture& texture, u32 max_side, std::vector<u8>& rgba, Vec2i& size) override;
    bool read_environment(const IEnvironmentBackend3D* environment, std::vector<f32>& rgb, Vec2i& size) override;
    std::shared_ptr<IReflectionCaptureBackend3D> create_reflection_capture(u32 side) override;
    bool capture_reflection(IReflectionCaptureBackend3D& capture, Scene3D& scene, Vec3f position,
                            const ReflectionCaptureOptions3D& options, IViewBackend3D* lighting,
                            RenderDebugStats3D& stats) override;
    bool global_illumination_lit(IViewBackend3D& view) const override;
    bool read_reflection_capture(IReflectionCaptureBackend3D& capture, std::vector<f32>& rgb, Vec2i& size) override;
    bool read_mesh(const IMeshBackend3D& mesh, u32 vertex_count, MeshData3D& out) override;
    bool read_texture(const Texture& texture, std::vector<u8>& texels, Vec2i& size) override;
    std::shared_ptr<IReflectionCaptureBackend3D> create_reflection_capture_from(Vec2i size,
                                                                                std::span<const f32> rgb) override;
    std::shared_ptr<IMaterialShaderBackend3D> create_material_shader(std::span<const u8> spirv) override;
    std::shared_ptr<ISurfaceShaderBackend3D>
    create_surface_shader(std::span<const std::span<const u8>, surface_variant_count3d> spirv) override;
    Texture create_map_array(Vec2i size, std::span<const u8* const> layers) override;
    Result3D<MaterialInputs3D> create_material_inputs(const MaterialShader3D&, std::span<const Texture>,
                                                      std::span<const DataBuffer>) override;
    std::shared_ptr<IViewBackend3D> create_view(Vec2i size, const ViewOptions3D& options) override;
    bool resize_view(IViewBackend3D& view, Vec2i size) override;
    bool renders_part(const IViewBackend3D& view, const Scene3D& scene, const IViewBackend3D* lit_by) const override;
    static bool renders_part(const GpuView3D& view, const Scene3D& scene, bool gi); // gi: one of its own
    bool render(IViewBackend3D& view, const Scene3D& scene, RenderDebugStats3D& stats) override;
    bool render_lit_by(IViewBackend3D& view, const Scene3D& scene, const IViewBackend3D& lit_by,
                       RenderDebugStats3D& stats) override;
    bool render_geometry(const GeometryTargets3D&, const Scene3D&, RenderDebugStats3D&) override;
    std::shared_ptr<IPreparedSceneBackend3D> prepare(const Scene3D&, const PrepareOptions3D&,
                                                     RenderDebugStats3D&) override;
    bool render_prepared(IViewBackend3D&, IPreparedSceneBackend3D&, RenderDebugStats3D&) override;
    bool render_geometry_prepared(const GeometryTargets3D&, IPreparedSceneBackend3D&, RenderDebugStats3D&) override;
    bool render_visibility(const VisibilityTargets3D&, IPreparedSceneBackend3D&, const VisibilityOptions3D&,
                           RenderDebugStats3D&) override;
    Result3D<SunShadow3D> render_sun_shadow(const Texture&, IPreparedSceneBackend3D&, Vec2i,
                                            RenderDebugStats3D&) override;
    Result3D<LocalShadows3D> render_local_shadows(const Texture&, IPreparedSceneBackend3D&,
                                                  std::span<const LocalShadowRequest3D>, Vec2i,
                                                  RenderDebugStats3D&) override;
    bool render_surface(const SurfaceTargets3D&, IPreparedSceneBackend3D&, const SurfaceOptions3D&,
                        RenderDebugStats3D&) override;
    const char* set_view_effects(IViewBackend3D&, const ViewEffects3D&) override;
    bool render_bloom(const BloomTargets3D&, const Texture&, const BloomOptions3D&, RenderDebugStats3D&) override;
    bool render_output(const RenderTarget&, const Texture&, const OutputOptions3D&, RenderDebugStats3D&) override;
    Result3D<PickResult3D> pick(IViewBackend3D& view, Vec2i pixel) override;
    bool warm_up(IViewBackend3D& view, const Scene3D& scene) override;

    // The format of views' depth buffers: D32_FLOAT, else D24_UNORM, else
    // D16_UNORM, as the device has them.
    SDL_GPUTextureFormat depth_format() const { return _depth_format; }

private:
    friend class GpuPreparedScene3D;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    friend class NativeRayScene;
#endif
    friend struct LocalShadowDepthProbe; // Focused regression access; no public shadow-map exposure.
    bool preparation_live(u64 frame) const;
    // Whether every draw's shaders and inputs are whole and this device's. With `refused`, the draws that are not are
    // put there (and the render leaves them out) in place of refusing the scene. Why is in _refusal.
    bool validate_material_inputs(const Scene3D& scene, std::span<const Texture> outputs = {}, u64* signature = nullptr,
                                  std::vector<const Scene3D::Draw*>* refused = nullptr) const;
    mutable const char* _refusal = nullptr;
    std::vector<const Scene3D::Draw*> _refused_draws; // of the render being made
    bool _refused_warned = false;
    mutable u64 _input_validation_epoch = 0;
    // validate_material_inputs' draws with a custom shader, surface shader or inputs (the others have nothing to
    // check), for a few scenes by their and their overlays' draw identities and revisions: indices into the scene's
    // draws, then the overlay's after them.
    struct InputScan {
        std::array<u64, 4> key{};
        std::vector<u32> draws;
    };
    mutable std::array<InputScan, 4> _input_scans{};
    mutable u32 _input_scan_next = 0;
    bool render_scene(IViewBackend3D&, const Scene3D&, RenderDebugStats3D&, GpuPreparedScene3D*);
    bool render_geometry_scene(const GeometryTargets3D&, const Scene3D&, RenderDebugStats3D&, GpuPreparedScene3D*);
    // In the order a scene's draws are made (shadow, pick and the occlusion's pre-pass are passes of their own).
    enum class Pass : u8 {
        Opaque,
        Wire,
        Alpha,
        Additive,
        Shadow,
        UnclippedSunShadow,
        Pick,
        Prepass,
        Occluder,
        Reactive,
        ReactiveWire,
        Visibility
    };
    // The directional map has a neutral clip plane and no hidden ID. whole_if_cut must still disappear.
    static Pass stock_sun_pass(bool skinned, DrawClip3D clip) {
        return !skinned && (clip == DrawClip3D::camera || clip == DrawClip3D::whole) ? Pass::UnclippedSunShadow
                                                                                     : Pass::Shadow;
    }
    // A caster's sun-shadow variant (DrawRef::sun_kind), read from its material once with its ref, not every render.
    static u8 sun_kind_of(const Scene3D::Draw& draw, bool skinned) {
        const Material3D& m = draw.material;
        return static_cast<u8>(u32(!m.double_sided) | (u32(m.blend == Blend3D::Mask) << 1) | (u32(skinned) << 2) |
                               (u32(stock_sun_pass(skinned, draw.clip) == Pass::UnclippedSunShadow) << 3) |
                               (u32(bool(m.surface.backend())) << 4));
    }
    enum class Unlit : u8 { Off, Colour, Textured };
    // A main-pass draw's baked lighting (Scene3D::baked_lighting): none, the probes' (mesh_baked*.frag), or its
    // copies' lightmaps (mesh_lightmap.vert with mesh_baked*.frag; a copy without one: the probes').
    enum class BakedVariant : u8 { Off, Probes, Lightmap };
    // (Re)makes `view`'s targets for its size, samples and HDR, in the colour
    // format the 2D backend draws in now.
    bool make_targets(GpuView3D& view);
    bool ensure_drawn_targets(GpuView3D& view); // what a render without TAA draws into
    // `mask`: for a Blend3D::Mask material, in the shadow, pick and pre-passes
    // and the unlit main pass (the generic main pass discards in mesh.frag itself).
    // `velocity`: the main pass of a frame with temporal anti-aliasing and no pre-pass: mesh_velocity's shaders and a
    // second colour target, written by opaque meshes and masked for the rest.
    // `skinned`: for a skinned copy's draws (every pass): the skinning vertex shaders and the layout with the second
    // vertex buffer. `fog`: the main pass's stock shaders with the fog applied (mesh_fog.frag / mesh_velocity_fog.frag;
    // a custom shader is not fogged). `lights`: the stock shaders with spot lights and the shadows of lights that are
    // not the sun (P3b: mesh_light.frag and its fog and velocity variants; a custom shader has neither).
    SDL_GPUGraphicsPipeline* pipeline(SDL_GPUTextureFormat format, u32 samples, bool cull, Pass pass, bool mask = false,
                                      SDL_GPUShader* custom = nullptr, bool velocity = false, bool skinned = false,
                                      bool fog = false, bool lights = false, Unlit unlit = Unlit::Off,
                                      bool indexed = false, const GpuSurfaceShader3D* surface = nullptr,
                                      bool compact_shadow = false, BakedVariant baked = BakedVariant::Off,
                                      GpuPipelineKey* warm_key = nullptr) const;
    // Pure requests shared by actual draws and conservative warm-up variants.
    struct MaterialPipeline {
        const GpuMaterialShader3D* custom;
        Unlit unlit;
        bool cull, mask, opaque_depth;
        Pass pass;
        // A surface shader's variants in place of the stock ones (never with `custom`, which takes its place).
        const GpuSurfaceShader3D* surface = nullptr;
    };
    struct MeshPipelineRequest {
        SDL_GPUTextureFormat format;
        u32 samples;
        MaterialPipeline material;
        bool velocity, skinned;
        bool fog = false, lights = false, indexed = false, materials = false;
        BakedVariant baked = BakedVariant::Off;
    };
    struct MaterialUniforms {
        f32 params[4], pbr[4], maps[4], emission[4], uv[4];
    };
    static_assert(sizeof(MaterialUniforms) == 80);
    // kin's stock lit material's slot 1 in the main and subsurface passes: the block, then its subsurface scattering
    // (kin_material_uniforms.inc.glsl's subsurface and subsurface_radius).
    struct StockMaterialUniforms {
        MaterialUniforms material;
        f32 subsurface[4], subsurface_radius[4];
    };
    static_assert(sizeof(StockMaterialUniforms) == 112);
    // A surface shader's slot 1: the stock block, then Material3D::shader_params (kin_surface_param), then subsurface
    // scattering's as the stock block's (which a surface made before them does not read).
    struct SurfaceMaterialUniforms {
        MaterialUniforms material;
        f32 surface[surface_param_count3d];
        f32 subsurface[4], subsurface_radius[4];
    };
    static_assert(sizeof(SurfaceMaterialUniforms) == 80 + 4 * surface_param_count3d + 32);
    static MaterialUniforms material_uniforms(const Material3D& material, Unlit unlit);
    MaterialPipeline material_pipeline(const Material3D& material, bool skinned, bool taa, bool velocity, bool fog,
                                       const GpuMesh3D* mesh) const;
    SDL_GPUGraphicsPipeline* pipeline(const MeshPipelineRequest& request, GpuPipelineKey* warm_key = nullptr) const;
    // The sky pass (sky.frag): a full-screen triangle at the far plane in the main pass's colour target (`velocity`:
    // the second target too, as the main pass with temporal anti-aliasing and no pre-pass has), only where the depth is
    // far.
    SDL_GPUGraphicsPipeline* sky_pipeline(SDL_GPUTextureFormat format, u32 samples, bool velocity) const;
    // The particle pass (P3c): the sprites' pipeline for a blend mode, in the main pass's colour target (`velocity`:
    // the second target too, masked), with the soft-particle fragment shader or not. Null where the shaders were not
    // made.
    SDL_GPUGraphicsPipeline* particle_pipeline(SDL_GPUTextureFormat format, u32 samples, ParticleBlend3D blend,
                                               bool soft, bool velocity, bool reactive = false, bool local = false,
                                               bool shadows = false, bool gpu = false) const;
    // The camera's turn into the pre-pass's velocity target, over the pre-pass's depth.
    SDL_GPUGraphicsPipeline* sky_velocity_pipeline(SDL_GPUTextureFormat depth, bool glossy = false) const;
    SDL_GPUGraphicsPipeline* fullscreen(SDL_GPUShader* fragment, SDL_GPUTextureFormat format) const;
    // The same, adding to the target (premultiplied: the target's alpha kept).
    SDL_GPUGraphicsPipeline* fullscreen_additive(SDL_GPUShader* fragment, SDL_GPUTextureFormat format) const;
    // The pre-pass with velocity, into a target of the two-float normal's size
    // and four floats, over a depth of `depth`.
    SDL_GPUGraphicsPipeline* velocity_pipeline(SDL_GPUTextureFormat depth, bool cull, bool mask, bool skinned = false,
                                               const GpuSurfaceShader3D* surface = nullptr, bool morph = false,
                                               bool indexed = false, SDL_GPUShader* guide = nullptr) const;
    u32 usable_samples(u32 wanted, SDL_GPUTextureFormat format) const;
    // The shadow map at `resolution` with up to `layers` layers (one a cascade),
    // made or remade: how many it has (fewer if the device could not make
    // them all, said once in the log), 0 without a map.
    u32 ensure_shadow_map(u32 resolution, u32 layers, u32 portal_layers = 0);
    // Records the compute passes that make `environment`'s filtered copies.
    void filter_environment(SDL_GPUCommandBuffer* commands, GpuEnvironment3D& environment);
    // An environment's textures at `w` x `h` (its picture's size), empty: for create_environment and the sky's own.
    std::shared_ptr<GpuEnvironment3D> allocate_environment(u32 w, u32 h);
    // Makes `view`'s pre-pass targets for its size, or reports they can't be made:
    // the depth and normals always; the occlusion's three targets (half the size
    // when `half`) with `want_ao`, the contact shadows' with `want_contact`.
    // With `velocity` the pre-pass's normals are four floats, the last two the velocity.
    bool ensure_ao_targets(GpuView3D& view, bool half, bool want_ao, bool want_contact, bool velocity);
    // The velocity target alone (_ao_normals as four floats), for the main pass that writes the velocity itself.
    bool ensure_velocity_target(GpuView3D& view);
    // Records the compute passes that turn the view's pre-pass into its occlusion.
    // `projection` is the one the main pass draws with (jittered, with temporal anti-aliasing).
    // With `blur_too` false only the first dispatch (the blur is then someone else's: blur_screen_space_both).
    bool build_ao_chain(SDL_GPUCommandBuffer* commands, GpuView3D& view, const Mat4f& projection, f32 radius);
    void compute_occlusion(SDL_GPUCommandBuffer* commands, GpuView3D& view, const Camera3D& camera,
                           const Mat4f& projection, const AmbientOcclusion3D& ao, f32 detail_reach, bool gi_contacts,
                           RenderDebugStats3D& stats, bool blur_too);
    // The blur of both, in one dispatch a direction (the two results at one size).
    void blur_screen_space_both(SDL_GPUCommandBuffer* commands, GpuView3D& view, const Mat4f& projection,
                                RenderDebugStats3D& stats, bool reference);
    // Records the compute passes that march the view's pre-pass toward the sun
    // (`sun`: toward it in world space) and blur the result.
    void compute_contact_shadows(SDL_GPUCommandBuffer* commands, GpuView3D& view, const Camera3D& camera,
                                 const Mat4f& projection, const ContactShadows3D& contact, const Vec3f& sun,
                                 RenderDebugStats3D& stats, bool blur_too = true);
    static const GpuTextureBackend* gpu_texture(const Texture&);
    const GpuTextureBackend* post_texture(const Texture&, bool attachment) const;
    // Temporal anti-aliasing's targets for the view, made or kept; false if they can't be.
    bool ensure_taa_targets(GpuView3D& view, bool sharpen);
    void release_taa(GpuView3D& view);
    // Occlusion culling's depth pyramid for a depth of w x h (the levels' sizes and count come back), and the depth it
    // is built from when no pre-pass makes one.
    bool ensure_pyramid(GpuView3D& view, u32 w, u32 h, std::array<std::pair<u32, u32>, GpuView3D::max_hiz_levels>& size,
                        u32& levels);
    void ensure_occluder_depth(GpuView3D& view);
    // A frame without temporal anti-aliasing: the history is no good any more (a later frame starts afresh, as after
    // release_taa), but the targets stay until age_targets lets them go.
    void suspend_taa(GpuView3D& view);
    u64 feature_bytes(const GpuView3D& view) const;
    static constexpr u32 _release_after = 120; // unused feature targets expire after 120 renders
    u32 _idle_occlusion_renders = 0; // renders since any view used occlusion culling: the renderer's second gathered
                                     // buffer goes at _release_after
    // Resolves `input` into the history and returns the picture to show.
    const GpuTexture* resolve_taa(SDL_GPUCommandBuffer* commands, GpuView3D& view, const GpuTexture& input,
                                  const TemporalAA3D& taa, bool reset, Vec2f jitter, bool reactive, bool reject,
                                  bool fixed_jitter, const GpuTexture* depth, bool overlaid, RenderDebugStats3D& stats);

    // render()'s stages, in the order they run, over a FrameCtx (defined in the .cpp)
    // that holds what they share. Each records into the frame's command buffer; any
    // pass in the middle of the frame is followed by resume_2d().
    bool prepare_frame_plan(GpuView3D&, const detail::FrameConfig3D&, bool reference);
    detail::FrameConfig3D frame_config(const GpuView3D&, const Scene3D&, detail::FrameConfig3D) const;
    struct FrameCtx;
    struct DrawRef;
    // Where each copy of `_refs` was last frame, into _taa_prev (a matrix a copy, flat as _visible is) and the
    // view's record for the next.
    // With `skinned` (some copy is) it also settles, for each copy, where its joint matrices of last frame start in the
    // view's last joints (_taa_prev_joint, ~0: none, so it is posed as now).
    // While the refs stay the same (_refs_serial) and the view's two records were made with the same groups, only the
    // copies that may have changed are looked at: the others' answers are last render's.
    void match_copies(const FrameCtx& ctx, JobSystem* jobs, bool skinned);
    // Its groups (_taa_groups) and each ref's place in them, this render's and last's.
    void group_copies(GpuView3D& view, bool history_usable, bool same_groups);
    u64 copy_group_key(const DrawRef& ref) const;
    void find_awake_copies(const FrameCtx& ctx); // _taa_awake
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    void select_ray_shadow(FrameCtx& ctx);
    void select_ray_gi(GpuView3D& view, const Scene3D& scene, RenderDebugStats3D& stats);
#endif
    // CameraEffects3D::motion_blur over `source` (the resolved picture): the blurred picture, or `source` itself where
    // the scene has none (or this frame cannot: no velocity, a reset).
    const GpuTexture* motion_blur(FrameCtx& ctx, const GpuTexture& source);
    // Its targets for an output of the view's size and tiles of `tile` pixels, made or kept; false if they can't be.
    bool ensure_blur_targets(GpuView3D& view, u32 tile);
    // CameraEffects3D::depth_of_field over `source`: the result, or `source` itself where the scene has none (or this
    // render cannot: no depth).
    const GpuTexture* depth_of_field(FrameCtx& ctx, const GpuTexture& source);
    bool ensure_dof_targets(GpuView3D& view, bool autofocus);
    // Subsurface scattering (Material3D::subsurface): the subsurface pass (main_pass over the scattering materials
    // alone, into _sss_light over the pre-pass's depth) and the spread (subsurface_scatter.comp); false where it could
    // not run (the main pass then draws them whole). Its targets; the add-back inside the main pass.
    bool subsurface_pass(FrameCtx& ctx);
    bool ensure_sss_targets(GpuView3D& view);
    SDL_GPUGraphicsPipeline* decal_pipeline(SDL_GPUTextureFormat format, SDL_GPUSampleCount samples, bool inside,
                                            bool mirrored, bool baked) const;
    void cover_scattered(FrameCtx& ctx); // dims _sss_scattered where decals cover it
    bool subsurface_combine(FrameCtx& ctx, SDL_GPURenderPass* pass, SDL_GPUTextureFormat depth_format,
                            SDL_GPUTextureFormat format, u32 samples);
    void setup_frame(FrameCtx& ctx);
    // Select the velocity path before planning the prepass. Allocate targets and apply jitter once its needs are known.
    void choose_temporal(FrameCtx& ctx);
    void setup_temporal(FrameCtx& ctx, bool needs_prepass);
    void fit_sun_shadow(FrameCtx& ctx); // the shadow map and its cascades or box
    bool portal_shadow_pass(FrameCtx& ctx);
    void cull_and_upload(FrameCtx& ctx); // what is seen, and the instance buffers
    void order_draws(FrameCtx& ctx);
    void choose_point_lights(FrameCtx& ctx);
    // P3b: the spot lights that reach the view; which spot and point lights have a shadow map (importance, hysteresis);
    // the moon's cascades; the views all those maps are drawn from. `build_local_shadows` then culls the casters for
    // each view on the CPU, decides which maps are kept from last render (the cache) and uploads what the others draw;
    // `local_shadow_pass` records them.
    void choose_local_lights(FrameCtx& ctx);
    // The light grid (the light variants'): the point and spot lights chosen, and for each cell of the view (tiles of
    // grid_tile pixels by slices of view depth) those whose reach touches it, uploaded for the main pass.
    void build_light_grid(FrameCtx& ctx);
    void build_local_shadows(FrameCtx& ctx);
    bool static_shadow_ref(const DrawRef& ref, const Scene3D& scene) const;
    SDL_GPUGraphicsPipeline* shadow_restore_pipeline();
    bool ensure_local_static_map();
    void clear_local_static();
    void prepare_shadow_mesh(GpuMesh3D& mesh, const MeshData3D& source, const MeshLodChain3D* chain);
    bool local_shadow_pass(FrameCtx& ctx);
    void push_local_lights(const FrameCtx& ctx, u32 s, u32 slot);
    // The local array made or kept (`side` x `side`, `layers` of them, which pack_local_maps fills: only ever more,
    // until it has been idle for _release_after renders; false where it could not be made), and the moon's (its own
    // side, `layers` cascades; how many it has, 0 where one could not be made).
    bool ensure_local_map(u32 side, u32 layers);
    u32 ensure_moon_map(u32 side, u32 layers);
    bool ensure_gi_sun_map(); // the GI's sun map (made once); false where there can be none
    void upload_joints(FrameCtx& ctx);
    void begin_commands(FrameCtx& ctx); // flushes 2D; environment and empty-shadow set-up
    bool shadow_pass(FrameCtx& ctx);
    // Track the targets actually used by a completed frame, including shared depth and velocity attachments.
    struct TargetUse {
        bool taa, ao, contact, depth, normals, occlusion, gi, subsurface, depth_of_field, motion_blur;
    };
    void age_targets(GpuView3D& view, RenderDebugStats3D& stats, TargetUse use);
    // The surface whose cut-out variants a cut-out material's passes use (none: the stock cut-out shaders).
    static const GpuSurfaceShader3D* cutout_surface(const Material3D& material);
    // A material's surface that moves its vertices (an offset: its vertex variants), or null.
    static const GpuSurfaceShader3D* moving_surface(const Material3D& material);
    // The surface a shadow caster is drawn by (it moves its vertices, or cuts it out), and the time it reads.
    static const GpuSurfaceShader3D* shadow_surface(const Material3D& material, bool skinned);
    static std::array<const ITextureBackend*, 6> surface_maps(const Material3D& material);
    static f32 shadow_time(const Scene3D& scene, const Material3D& material);
    // What a geometry pass (shadow, occluder, pick, pre-, visibility) needs of a material's surface: its cut-out's
    // variants, or its vertex variants (a pipeline of its own), or null.
    static const GpuSurfaceShader3D* pass_surface(const Material3D& material) {
        if (const auto* s = cutout_surface(material))
            return s;
        return moving_surface(material);
    }
    f32 _cutout_time = 0; // Scene3D::time, for surface cut-outs (bind_cutout)
    // For moving surfaces' vertices (bind_offset): Scene3D::time now and the time of the frame before (the
    // velocity's previous position), the camera and its forward.
    f32 _offset_time[2] = {0.0f, 0.0f};
    Vec3f _offset_eye{}, _offset_forward{0.0f, 0.0f, -1.0f};
    SDL_GPUGraphicsPipeline* geometry_pipeline(SDL_GPUTextureFormat depth, bool cull, bool mask, bool skinned,
                                               bool indexed, const GpuSurfaceShader3D* surface = nullptr) const;
    bool draw_geometry(FrameCtx&, SDL_GPURenderPass*, SDL_GPUTextureFormat depth, bool second);
    void prepass(FrameCtx& ctx);
    void screen_space(FrameCtx& ctx);
    void draw_velocity(FrameCtx& ctx, SDL_GPURenderPass* pass, u32 which, SDL_GPUTextureFormat depth_format);
    void overlay_velocity(FrameCtx& ctx);
    u32 unused_shader_features(const FrameCtx& ctx);
    bool main_pass(FrameCtx& ctx);       // false: the pass could not begin (2D is resumed already)
    void resolve_history(FrameCtx& ctx); // the temporal resolve
    void pick_pass(FrameCtx& ctx);
    void push_frame_uniforms(FrameCtx& ctx, u32 s, u32 slot = 0, bool record_history = true);
    // Lights3D::sky_lights_scene: the sky drawn into a small panorama and filtered, when it has moved enough.
    void sky_environment(FrameCtx& ctx);
    // The reflection array the light variants read at binding 6 (uEnvSpecular): layer 0 the environment's specular
    // copied, the layers after it the probes' chosen this render, each filtered when its capture changed; their records
    // in ctx (push_frame_uniforms). Nothing without an environment or probes.
    std::array<SDL_GPUTextureSamplerBinding, 2> environment_maps(const FrameCtx& ctx) const;
    SDL_GPUTextureSamplerBinding reflection_map(const FrameCtx& ctx);
    void prepare_reflections(FrameCtx& ctx);
    // Screen-space reflections: the trace (after the pre-pass, its compute with the others), and the copy of the
    // frame's lit picture the next frame's trace reads (after the temporal resolve).
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    void view_ray_params(FrameCtx&, NativeRayReflections&, std::array<SDL_GPUTextureSamplerBinding, 5>& lighting);
    bool trace_ray_reflections(FrameCtx&, bool screen);
    // GiProbes3D::native_near_reach: short rays round each receiver, on the probes' resolved light.
    void near_light(FrameCtx&);
    SDL_GPUComputePipeline* make_near_light_pipeline() const;
    SDL_GPUComputePipeline* _near_light_pipeline = nullptr;
    struct ReflectionScene {
        std::weak_ptr<NativeRayScene> rays;
        u64 source, budget, frame;
        u32 capacity; // copies
    };
    std::vector<ReflectionScene> _reflection_scenes;
    NativeRayDraws _reflection_draws; // the trace being recorded's, empty between them
    struct ReflectionPose {
        u64 source = 0, frame = 0;
        std::vector<Mat4f> joints;
        std::shared_ptr<GpuMesh3D> mesh;
    };
    std::vector<ReflectionPose> _reflection_poses;
    Mesh3D reflection_pose(const GpuMesh3D&, std::span<const Mat4f>);
    void select_reflection_scene(GpuView3D&, const Scene3D& source, const NativeRayDraws& geometry);
    static const GpuMesh3D* reflection_mesh(const Scene3D::Draw& draw);
    void reflection_geometry(const Scene3D& scene, NativeRayDraws& rigid, u32& proxies);
    void ensure_glossy_pipeline();
    bool prepare_glossy(FrameCtx&);
    bool resolve_glossy(FrameCtx&);
    GpuShader _glossy_shader;
    SDL_GPUComputePipeline* _glossy_pipeline = nullptr;
#endif
    bool ssr_trace(FrameCtx& ctx);
    bool trace_screen_reflections(FrameCtx& ctx);
    void ssr_pyramid(FrameCtx& ctx, bool reflection);
    // Optional pipelines are shared by all views, including those prepared by warm_up.
    void ensure_effect_pipelines(const GpuView3D&, const Scene3D&, bool contact);
    void ensure_cluster_pipelines(bool occlusion);
    void ensure_fog_and_reflections(const Scene3D&, bool float_picture);
    void ensure_morph_pipeline();
    bool ensure_environment_filter();
    bool ensure_panorama_pipeline();
    bool ensure_probe_copy_pipeline();
    void ensure_camera_pipelines(const GpuView3D&, const Scene3D&);
    void ensure_temporal_pipeline();
    bool ensure_upscaling_pipelines();
    bool ensure_subsurface_pipeline();
    void ensure_cloud_pipelines();
    bool ensure_particle_pipelines();

    // A capture can borrow another view's lighting instead of rebuilding its GI scene and probes.
    void record_gi_scene(FrameCtx& ctx);
    void record_gi_probes(FrameCtx& ctx);
    // G5, global illumination (gpu_gi3d.cpp). make_gi: whether the device can (else
    // RendererCapabilities3D::global_illumination is false) and what costs little, with the renderer.
    // ensure_gi_pipelines: its compute pipelines, with the first scene that has it: a driver without them in its
    // cache takes seconds, which a game without global illumination should not wait for. False: not available.
    // gi_scene: the view's GI scene for `scene`, built (compute passes into `commands`) when it has none or what it
    // is made of changed; true when the view has one for this render. draw_gi_view: RenderDebugOptions3D::gi_view
    // over the main pass (`pass`: its colour `format`, `samples`, its velocity target's format or INVALID), traced
    // with `view_projection` (the one the pass draws with).
    void make_gi();
    bool ensure_gi_pipelines();
    void release_gi_pipelines();
    bool gi_scene(SDL_GPUCommandBuffer* commands, GpuView3D& view, const Scene3D& scene, RenderDebugStats3D& stats);
    // G5b: the lit scene and the probes' update, after gi_scene (compute passes into `commands`): the sky the probes'
    // rays meet is `environment` (null: the hemisphere of Lights3D::ambient and ground_ambient) turned by
    // `to_environment`. True when the probes' light is in the picture this render.
    bool gi_probes(SDL_GPUCommandBuffer* commands, GpuView3D& view, const Scene3D& scene,
                   const GpuEnvironment3D* environment, const Mat4f& to_environment, RenderDebugStats3D& stats,
                   const PortalSunPlan& portals, SDL_GPUTexture* portal_depth, f32 portal_texel
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
                   ,
                   const std::shared_ptr<NativeGpuTimestamp>& timestamps = {}
#endif
    );
    // What the light variants bind for global illumination (samplers 12 and 13: the probes' light on the view, when
    // `resolved`), dummies without; and the probes' three atlases as the compute and the debug view read them.
    std::array<SDL_GPUTextureSamplerBinding, 3> gi_bindings(const GpuView3D& view, bool resolved) const;
    std::array<SDL_GPUTextureSamplerBinding, 3> gi_atlases(const GpuView3D& view, bool lit) const;
    // G5c: the probes' light on what the pre-pass drew, at half the view's size (gi_resolve.comp), after it and its
    // compute (`projection`: the one it drew with; `jittered`: temporal anti-aliasing's, which each texel's keeping
    // from the render before evens out); true when it was read.
    // `source`: another view whose probes light this one's pixels (a capture borrowing them; null: its own).
    bool gi_resolve(SDL_GPUCommandBuffer* commands, GpuView3D& view, const GpuView3D* source, const Scene3D& scene,
                    const Mat4f& projection, bool jittered, RenderDebugStats3D& stats);
    // GlobalIllumination3D::area_lights: their light on what the pre-pass drew (gi_area.comp), after gi_resolve; true
    // when it was (the main pass then reads it in the coverage's place).
    bool gi_area(SDL_GPUCommandBuffer* commands, GpuView3D& view, const Scene3D& scene, const Mat4f& projection,
                 RenderDebugStats3D& stats);
    // Fog3D::sun_shadows: the share of the fog's air the sun reaches along each ray, walked through the sun's shadow
    // map on what the pre-pass drew (fog_sun.comp), after it; true when it was.
    bool fog_sun(SDL_GPUCommandBuffer* commands, GpuView3D& view, FrameCtx& ctx, RenderDebugStats3D& stats);
    // And its light added to the main pass's picture, once a pixel (fog_sun_apply.frag).
    void fog_sun_apply(FrameCtx& ctx);
    bool fog_sun_apply(FrameCtx& ctx, SDL_GPURenderPass* pass, SDL_GPUTextureFormat depth_format,
                       SDL_GPUTextureFormat format, u32 samples); // in the main pass
    // Fog3D::volumetric: the point and spot lights' light in the fog's air, lit in a volume over the view and summed
    // along its rays (fog_volume.comp, fog_volume_integrate.comp), after the local shadows; true when it was.
    bool fog_volume(SDL_GPUCommandBuffer* commands, GpuView3D& view, FrameCtx& ctx, RenderDebugStats3D& stats);
    // And the sums added to the main pass's picture, once a pixel at the pre-pass's depth (fog_volume_apply.frag).
    void fog_volume_apply(FrameCtx& ctx);
    // Scene3D::clouds: the noise made on first use, then this frame's walk and its blend with the last (true when there
    // are clouds to draw); and their drawing in the main pass, over the sky and what is farther (clouds_apply.frag).
    bool clouds(FrameCtx& ctx);
    bool clouds_trace(FrameCtx& ctx); // (after the pre-pass: its depth bounds the rays)
    bool make_cloud_noise(SDL_GPUCommandBuffer* commands, RenderDebugStats3D& stats);
    // The clouds' block and the atmosphere they are lit through, for this render (once; FrameCtx::cloud_params).
    void make_cloud_params(FrameCtx& ctx);
    // The clouds' coverage map: Clouds3D::weather_map's, else the default (made with the noise).
    SDL_GPUTexture* cloud_weather(const Scene3D& scene) const;
    // The fog as the clouds leave it (FrameCtx::fog_sky, fog_look), from setup_frame.
    void fog_under_clouds(FrameCtx& ctx);
    // Clouds3D::shadows: the map (in clouds(), from its uniforms) and its share on what the pre-pass drew, with the
    // contact shadows' (after them in the pre-pass): true when laid.
    bool cloud_shadow_map(FrameCtx& ctx, const void* clouds_block); // (the walk's CloudParamUniforms)
    bool cloud_shadow_screen(FrameCtx& ctx);
    void clouds_apply(FrameCtx& ctx, SDL_GPURenderPass* pass, SDL_GPUTextureFormat depth_format,
                      SDL_GPUTextureFormat format, u32 samples, bool velocity);
    SDL_GPUGraphicsPipeline* clouds_pipeline(SDL_GPUTextureFormat depth, SDL_GPUTextureFormat format, u32 samples,
                                             bool velocity) const;
    // The same inside the main pass (its targets' formats and samples), between the opaque draws and the blended ones.
    bool fog_volume_apply(FrameCtx& ctx, SDL_GPURenderPass* pass, SDL_GPUTextureFormat depth_format,
                          SDL_GPUTextureFormat format, u32 samples);
    // The view's GI scene and probes as the shaders read them (kin_gi.inc.glsl's KinGiScene, 5 vec4s, into `scene`;
    // KinGiProbes, 7, into `probes`; either may be null).
    static constexpr f32 gi_normal_bias = 0.3f; // probe lookup offset; AO covers the detail beneath it
    void gi_uniforms(const GpuView3D& view, f32 intensity, bool lit, f32* scene, f32* probes) const;
    void draw_gi_view(SDL_GPUCommandBuffer* commands, SDL_GPURenderPass* pass, const GpuView3D& view,
                      const Scene3D& scene, const Mat4f& view_projection, SDL_GPUTextureFormat format, u32 samples,
                      SDL_GPUTextureFormat velocity_format, bool encode);
    bool read_gi_scene(IViewBackend3D& view, GiScene3D& out) override;
    void release_gi(GpuView3D& view);
    // A surface material's stand-in in the GI scene: what its surface (a graph's, a surface shader's) makes of it over
    // its UV square, gi_proxy_side texels a side, read by the voxelizer in place of the material's base and emissive
    // maps (which may hold whatever a graph samples: a mask, a normal map). `base`: its base colour and alpha, in the
    // colour format of materials' maps; `emission`: its emission (linear RGBA16F), made only for a material that emits,
    // by its own fields (Material3D::emits_light) or its surface's (SurfaceTraits3D::emission): the GI's emitters are
    // those alone. Drawn with a white vertex colour: the voxelizer multiplies it by the copy's where the surface reads
    // it (SurfaceTraits3D::vertex_color, vertex_alpha). bake_gi_proxies makes those a render's GI scene lacks, before
    // its passes (each material drawn twice into the 2D frame's commands, unlit and lit by nothing, and gi_proxy.frag
    // takes the second from the first), once a look (gi_proxy_key); the unused are let go. An animated surface is
    // pictured at the time of its bake.
    struct GiProxy {
        Texture base, emission;
        u64 used = 0; // the 2D frame that last asked for it
        f32 time = 0; // a later reflection view may need more channels at the original bake time
        bool tried_finish = false;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
        Texture finish, layers; // signed tangent XY + roughness/metallic, then occlusion + clear coat
#endif
    };
    static bool gi_proxied(const Material3D& material);
    static u64 gi_proxy_key(const Material3D& material);
    const GiProxy* gi_proxy(const Material3D& material); // null: none (not a surface material, or none made)
    void bake_gi_proxies(const Scene3D& scene);
    bool bake_gi_proxy(const Material3D& material, GiProxy& out, bool finish);
    void release_gi_proxies();
    std::unordered_map<u64, GiProxy> _gi_proxies;
    Mesh3D _gi_proxy_quad; // the UV square, facing +y
    struct ProxyTargets {
        Texture unlit, dark, depth;
    };
    std::array<ProxyTargets, 2> _gi_proxy_targets; // GI and detailed reflection bakes
    GpuShader _gi_proxy_shader;                    // gi_proxy.frag
    bool _gi_proxy_broken = false;                 // what a bake needs could not be made: none are
    bool _gi_available = false;
    bool _gi_warned = false;
    SDL_GPUComputePipeline* _gi_clear = nullptr;      // gi_clear.comp
    SDL_GPUComputePipeline* _gi_voxelize = nullptr;   // gi_voxelize.comp
    SDL_GPUComputePipeline* _gi_attributes = nullptr; // gi_voxelize_attributes.comp
    SDL_GPUComputePipeline* _gi_flood = nullptr;      // gi_flood.comp
    SDL_GPUComputePipeline* _gi_light = nullptr;      // gi_light.comp
    SDL_GPUComputePipeline* _gi_place = nullptr;      // gi_probe_place.comp
    SDL_GPUComputePipeline* _gi_trace = nullptr;      // gi_probe_trace.comp
    SDL_GPUComputePipeline* _gi_update = nullptr;     // gi_probe_update.comp
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    SDL_GPUComputePipeline* _gi_update_adaptive = nullptr;
#endif
    SDL_GPUComputePipeline* _gi_resolve = nullptr; // gi_resolve.comp
    // The same two for probes without histories apart, and where no light has just changed (null: the whole ones).
    SDL_GPUComputePipeline *_gi_update_plain = nullptr, *_gi_resolve_plain = nullptr;
    SDL_GPUComputePipeline* _gi_surface = nullptr;   // gi_surface.comp
    SDL_GPUComputePipeline* _gi_area = nullptr;      // gi_area.comp
    SDL_GPUComputePipeline* _gi_area_fill = nullptr; // gi_area_fill.comp
    SDL_GPUSampler* _gi_linear = nullptr;            // filtered, clamped on all three axes
    GpuTexture _gi_none;                             // 1 x 1 x 1, zero: the probes' bindings without probes
    GpuShader _gi_view_shader;                       // gi_view.frag
    SDL_GPUSampler* _gi_sampler = nullptr;           // texel by texel, clamped (the shaders fetch)
    // A build's copies (each draw's in a run: placing, normals, colour, first joint) and their joint matrices, a small
    // buffer bound where a draw has no skin, the lights, the blocks to make (a list, and a bit each); grow.
    // gi_scene's draws, and their copies within the GI's reach: each render's, kept for their memory.
    struct GiJob {
        const Scene3D::Draw* draw;
        const GpuMesh3D* mesh;
        u32 triangles, index_first, base_vertex;
        bool skinned;
        u32 emitter;          // its emitter's number, 0: none (its emission's strength is in its voxels)
        bool live_tint;       // the emitter supplies the independent colour as well as strength
        const GiProxy* proxy; // a surface material's stand-in (its maps' place), or null
    };
    struct GiCopyRef {
        u32 job;
        const MeshInstance3D* instance;
        u32 skin; // its first joint matrix
        Bounds3D box;
        u64 hash;
    };
    std::vector<GiJob> _gi_jobs;
    std::vector<GiCopyRef> _gi_copy_refs;
    u64 _gi_lists_serial = 0; // counts the times both were made anew, by any view (GpuView3D::Gi::KeptLists)
    std::shared_ptr<GpuBuffer> _gi_copies, _gi_joints, _gi_empty, _gi_lights, _gi_blocks, _gi_dirty;
    // Fixed windows can reuse scratch across views. Let the last view's release free it.
    std::weak_ptr<GpuBuffer> _gi_fixed_owners, _gi_fixed_seeds;
    // The emitters' strengths (GpuView3D::Gi::emitters.strength) of the last GI scene made: the GI's light and its view
    // read them.
    std::shared_ptr<GpuBuffer> _gi_emitters;
    // Area lights' reflections in the light variants: the LTC tables, and a buffer bound where there are none.
    std::shared_ptr<GpuBuffer> _area_ltc, _area_dummy;
    GpuTexture _area_cache_none; // 1 x 1 x 1: gi_light.comp's cache binding without area lights
    // The sky's triangle into a render pass (mode 0: colour, 1: colour and velocity, 2: velocity only; see the .cpp).
    void draw_sky(FrameCtx& ctx, SDL_GPURenderPass* pass, u32 mode);
    // Scene3D::decals, in the main pass after the scene's opaque meshes (decal.vert/frag). `shared` is the custom
    // material layout's twelve samplers as the pass binds them (the shadow maps, environment, occlusion); each decal
    // puts its own picture and normal map in their places.
    void draw_decals(FrameCtx& ctx, SDL_GPURenderPass* pass, std::array<SDL_GPUTextureSamplerBinding, 12> shared);
    // Before the frame's passes: the decals in the view, as records in one storage buffer (decal.vert's KinDecal) and
    // runs of them that share their pictures, sampler and pipeline (one instanced draw each, in the order added).
    void prepare_decals(FrameCtx& ctx);
    struct DecalRecord {
        f32 model[16], to_decal[16], colour[4], surface[4], fade[4];
    };
    static_assert(sizeof(DecalRecord) == 176);
    struct DecalRun {
        u32 first = 0, count = 0;
        Texture texture, normal;
        Wrap3D wrap = Wrap3D::Clamp;
        bool inside = false, mirrored = false;
    };
    std::vector<DecalRecord> _decal_records;
    std::vector<u32> _decal_order, _decal_group; // the drawing order, and each decal's picture group
    std::vector<DecalRun> _decal_runs;
    std::shared_ptr<GpuBuffer> _decal_buffer;
    // P3c: the frame's particle batches (the scene's draw_particles, then the weather's), culled, sorted and written to
    // the instance buffer; draw_particles() then records them into the main pass.
    struct ParticleSource {
        const ParticleLook3D* look;
        const ParticleSprite3D* sprites;
        u32 count;
        bool weather;
        u64 history;
    };
    static bool scene_has_soft_particles(const Scene3D& scene);
    void prepare_weather(FrameCtx& ctx);
    std::vector<ParticleSource> particle_sources(const Scene3D& scene) const;
    void prepare_particle_casts(FrameCtx& ctx, std::span<const ParticleSource> sources);
    u32 select_particles(FrameCtx& ctx, std::span<const ParticleSource> sources);
    void match_particles(FrameCtx& ctx, u32 total);
    void upload_particles(FrameCtx& ctx, u32 total);
    void prepare_particles(FrameCtx& ctx);
    void prepare_gpu_particle_order(const std::shared_ptr<GpuParticles3D>&, const Camera3D&, const GpuFrustum&, bool);
    void draw_particles(FrameCtx& ctx, SDL_GPURenderPass* pass, bool reactive = false, u32 batch = ~0u, u32 first = 0,
                        u32 count = 0);
    bool reactive_pass(FrameCtx& ctx);
    SDL_GPUGraphicsPipeline* particle_cast_pipeline() const;
    struct ParticleCastView {
        Mat4f matrix;
        struct Range {
            u32 batch, first, count;
        };
        std::vector<Range> ranges;
        u64 key = 0;
        bool unstable = false, packed = false;
    };
    const ParticleCastView* particle_cast_view(const Mat4f&) const;
    const ParticleCastView& build_particle_cast_view(FrameCtx&, const Mat4f&, bool pack);
    void upload_particle_casts(FrameCtx&);
    std::vector<ParticleCastView> _particle_cast_views;
    bool draw_particle_shadows(FrameCtx& ctx, SDL_GPURenderPass* pass, const Mat4f& light_view, bool local,
                               u32 cascade = 0, Vec4f clip = {0, 0, 0, 1});
    void resume_2d();
    // `buffer` as a storage buffer of at least `bytes` (grown to twice its size, and not under `minimum`).
    void ensure_buffer(std::shared_ptr<GpuBuffer>& buffer, u32 bytes, u32 minimum,
                       SDL_GPUBufferUsageFlags usage = SDL_GPU_BUFFERUSAGE_GRAPHICS_STORAGE_READ);
    static Pass pass_of(const Material3D& material);
    // A material's texture as a binding: its own, or a white one without, or for the picture the render draws into (a
    // mirror's own reflection in its view: `_drawn_picture`), which a draw may not read while it is drawn.
    SDL_GPUTexture* _drawn_picture = nullptr;
    SDL_GPUTextureSamplerBinding texture_binding(const Texture& texture, Wrap3D wrap_u, Wrap3D wrap_v,
                                                 std::optional<TextureSampler3D> sampler = {});
    void bind_cutout(SDL_GPUCommandBuffer* commands, SDL_GPURenderPass* pass, const Material3D& material);
    // A moving surface's vertex block (its parameters, the clock, the camera, the maps' transform) and its maps as the
    // vertex samplers, for a draw with its vertex variant (moving_surface, not skinned); nothing for another.
    void bind_offset(SDL_GPUCommandBuffer* commands, SDL_GPURenderPass* pass, const Material3D& material, bool skinned);

    GpuRenderer2DBackend* _owner = nullptr;
    GpuDevice* _device = nullptr;
    SDL_GPUTextureFormat _depth_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUTextureFormat _shadow_format = SDL_GPU_TEXTUREFORMAT_INVALID; // depth that can be sampled
    RendererCapabilities3D _capabilities;
    GpuShader _indexed_vertex, _indexed_unlit_vertex, _indexed_unlit_textured_vertex, _indexed_prepass_vertex;
    // Temporal anti-aliasing over retained tables: the indexed velocity variants (each table row's matrix of the frame
    // before in a buffer of the table's, RetainedTable::previous). All or none: without them TAA streams every copy.
    GpuShader _velocity_indexed_vertex, _velocity_lightmap_indexed_vertex, _draw_material_velocity_vertex,
        _prepass_velocity_indexed_vertex;
    std::array<GpuShader, 4> _opaque_material_velocity_fragments;
    bool _taa_retained_available = false;
    // Merged draws with baked lighting (the materials' table and the bake): the lightmapped copies' vertex shaders
    // (plain and velocity) and the discard-free opaque fragments by fog + 2 x velocity. Without them a bake draws each
    // draw apart, as before.
    GpuShader _draw_material_lightmap_vertex, _draw_material_velocity_lightmap_vertex;
    std::array<GpuShader, 4> _opaque_material_baked_fragments;
    bool _baked_materials_available = false;
    // Under TAA, a draw whose copies may sit in a retained table: one whose pass has an indexed velocity variant (not a
    // surface that moves its vertices, not a morphing mesh).
    bool taa_retainable(const DrawRef& ref) const;
    GpuShader _draw_material_vertex;
    std::array<GpuShader, 4> _draw_material_fragments;   // base, fog, lights, lights+fog
    std::array<GpuShader, 4> _opaque_material_fragments; // same shading, no unreachable alpha discard
    bool _draw_materials_available = false;
    GpuShader _vertex_shader;   // mesh.vert
    GpuShader _fragment_shader; // mesh.frag
    // Optional unlit main-pass variants. Fog, skinning, custom shaders and TAA use the general shaders.
    bool _unlit_available = false;
    GpuShader _unlit_vertex_shader, _unlit_textured_vertex_shader;
    GpuShader _unlit_shader, _unlit_textured_shader, _unlit_mask_shader, _unlit_textured_mask_shader;
    GpuShader _shadow_shader;         // shadow.frag
    GpuShader _shadow_restore_shader; // shadow_restore.frag, optional static-depth reuse
    GpuShader _portal_shadow_shader;  // portal_shadow.frag, first-hop solar path boundary
    GpuShader _shadow_vertex_shader;  // shadow.vert
    GpuShader _fullscreen_shader;     // fullscreen.vert
    GpuPost3D _post;
    GpuShader _pick_shader; // pick.frag
    GpuShader _visibility_shader, _visibility_mask_shader;
    GpuShader _shadow_mask_shader; // shadow_mask.frag
    GpuShader _sun_unclipped_vertex_shader, _sun_mask_unclipped_vertex_shader;
    GpuShader _shadow_mask_vertex_shader;      // shadow_mask.vert
    GpuShader _pick_mask_shader;               // pick_mask.frag
    GpuShader _prepass_vertex_shader;          // prepass.vert
    GpuShader _prepass_shader;                 // prepass.frag
    GpuShader _prepass_mask_shader;            // prepass_mask.frag
    GpuShader _prepass_velocity_vertex_shader; // prepass_velocity.vert
    GpuShader _prepass_velocity_shader;        // prepass_velocity.frag
    GpuShader _prepass_velocity_mask_shader;   // prepass_velocity_mask.frag
    GpuShader _mesh_velocity_vertex_shader;    // mesh_velocity.vert
    GpuShader _mesh_velocity_shader;           // mesh_velocity.frag
    // P3a: fog variants of the two stock mesh fragment shaders, and the sky's. Absent, and the features off (said
    // once), if they cannot be made.
    GpuShader _mesh_fog_shader;          // mesh_fog.frag
    GpuShader _mesh_velocity_fog_shader; // mesh_velocity_fog.frag
    // P3b: the light variants (spot lights, local and moon shadows), each with and without fog and velocity. Absent,
    // and the features off (said once), if they cannot be made.
    GpuShader _mesh_light_shader;              // mesh_light.frag
    GpuShader _mesh_light_fog_shader;          // mesh_light_fog.frag
    GpuShader _mesh_velocity_light_shader;     // mesh_velocity_light.frag
    GpuShader _mesh_velocity_light_fog_shader; // mesh_velocity_light_fog.frag
    bool _lights_available = false;
    // Baked lighting's variants (Scene3D::baked_lighting): mesh_lightmap.vert, its indexed and velocity variants, and
    // the light variants' fragment shaders reading the bake (mesh_baked*.frag: a copy's lightmap, else the probes'), by
    // fog + 2 velocity.
    GpuShader _lightmap_vertex, _lightmap_indexed_vertex, _velocity_lightmap_vertex;
    std::array<GpuShader, 4> _baked_fragments;
    bool _baked_available = false;
    // What the baked variants bind without a bake's own (never read then): a black page and black probes.
    std::shared_ptr<GpuBakedLighting3D> _no_baked_lighting;
    bool _lights_warned = false;
    GpuShader _sky_shader;                             // sky.frag
    GpuShader _sky_velocity_shader;                    // sky_velocity.frag
    GpuShader _sky_velocity_only_shader;               // sky_velocity_only.frag
    GpuShader _sky_env_shader;                         // sky_env.frag
    SDL_GPUComputePipeline* _morph_pipeline = nullptr; // morph_blend.comp
    // Scene3D::decals: the box's vertex shader and the lit projection (decal.vert, decal.frag).
    GpuShader _decal_vertex_shader;
    GpuShader _decal_shader;
    GpuShader _decal_baked_shader; // with a bake: lit by its probes (decal_baked.frag)
    GpuShader _decal_cover_shader; // what they cover of the scattered light (decal_cover.frag)
    bool _part_warned = false;
    bool _gi_unread_warned = false;
    bool _decals_warned = false;
    // P3c: particles (the billboards' vertex shader, the fragment shader and its soft-particle variant).
    GpuShader _particle_vertex_shader; // particle.vert
    GpuShader _particle_shader;        // particle.frag
    GpuShader _particle_soft_shader;   // particle_soft.frag
    GpuShader _particle_gpu_temporal_vertex, _particle_gpu_vertex, _particle_gpu_light, _particle_gpu_shadow;
    GpuShader _particle_temporal_vertex;
    GpuShader _reactive_shader, _particle_reactive_shader, _particle_soft_reactive_shader;
    GpuShader _particle_light_vertex, _particle_light_shader, _particle_soft_light_shader;
    GpuShader _particle_reactive_light_shader, _particle_soft_reactive_light_shader;
    GpuShader _particle_shadow_vertex, _particle_shadow_shader, _particle_soft_shadow_shader;
    GpuShader _particle_reactive_shadow_shader, _particle_soft_reactive_shadow_shader;
    GpuShader _particle_cast_shader;
    struct CompositionLook {
        f32 axis[4], atlas[4], stretch[4], tint[4], disc[4], flags[4];
        u32 range[4];
        f32 right[4], up[4], eye[4], forward[4];
    };
    struct CompositionMip {
        u32 rect[4], meta[4];
    };
    struct CompositionImage {
        Texture texture;
        SDL_GPUTexture* handle = nullptr;
        u64 key = 0;
        u32 first_mip = 0, levels = 1;
        bool unstable = false;
    };
    struct CompositionRect {
        u32 x, y, width, height, layer;
    };
    std::vector<CompositionImage> _composition_images;
    std::vector<CompositionRect> _composition_rects;
    std::shared_ptr<GpuTextureBackend> _composition_atlas;
    std::shared_ptr<GpuDataBuffer> _composition_current, _composition_previous, _composition_order, _composition_looks,
        _composition_mips, _composition_anchors, _composition_arguments;
    std::vector<CompositionLook> _composition_look_data;
    std::vector<u32> _composition_batches;
    u32 _composition_count = 0, _composition_segments = 0;
    bool _composition_active = false, _composition_decode = false;
    u32 _composition_idle = 0;
    GpuShader _composition_vertex, _composition_fragment, _composition_reactive, _composition_atlas_shader;
    SDL_GPUComputePipeline *_composition_gather = nullptr, *_composition_keys = nullptr, *_composition_args = nullptr;
    void prepare_particle_composition(FrameCtx&);
    void order_particle_composition(FrameCtx&);
    void draw_particle_composition(FrameCtx&, SDL_GPURenderPass*, bool reactive, u32 segment = 0);
    SDL_GPUGraphicsPipeline* particle_composition_pipeline(SDL_GPUTextureFormat, u32 samples, bool reactive) const;
    void prepare_particle_atlas(std::span<const Texture>, bool decode);
    void composition_buffer(std::shared_ptr<GpuDataBuffer>&, u32 bytes, SDL_GPUBufferUsageFlags usage);
    SDL_GPUComputePipeline* _particle_simulate = nullptr;
    SDL_GPUComputePipeline *_particle_order_init = nullptr, *_particle_order_merge = nullptr;
    u64 _particle_serial = 0;
    bool _particles_available = false;
    bool _soft_particles_available = false;
    bool _particles_warned = false;
    bool _particle_shadows_warned = false;
    bool _particles_overflow_warned = false;
    std::shared_ptr<GpuBuffer> _particle_buffer; // the frame's sprites, batch by batch (GpuParticle3D); grows
    struct ParticleBatch {
        ParticleLook3D look;
        std::shared_ptr<GpuParticles3D> gpu;
        std::shared_ptr<GpuView3D::GpuParticleHistory> gpu_history;
        bool gpu_history_known = false, composed = false;
        Texture texture;       // the look's, kept for the draw
        u32 first = 0;         // in the instance buffer, after culling and sorting
        u32 ring_first = 0;    // with `windowed`: where in its emitter's ring the batch starts (it wraps round)
        bool windowed = false; // the slots of the ring that may hold a particle, not all of it
        u32 count = 0;
        f32 depth = 0.0f;  // the batch's mean depth along the camera's forward (batches are drawn far to near)
        bool soft = false; // reads the depth
        u64 source = 0;
        u64 look_key = 0;
        bool unstable = false;
    };
    std::vector<ParticleBatch> _particle_batches;
    struct ParticleCastBatch {
        ParticleLook3D look;
        std::shared_ptr<GpuParticles3D> gpu;
        u32 first = 0, count = 0;
        Vec3f centre{};
        f32 radius = 0;
    };
    std::vector<ParticleCastBatch> _particle_cast_batches;
    std::vector<ParticleSprite3D> _particle_cast_sprites;
    std::vector<u32> _particle_cast_order;     // compact per-map source indices
    std::vector<u32> _particle_history_lookup; // bounded previous-history lookup scratch
    std::shared_ptr<GpuBuffer> _particle_cast_buffer;
    std::shared_ptr<GpuBuffer> _particle_previous;
    std::vector<GpuView3D::ParticleHistory> _particle_history_now;
    u32 _particle_cast_idle = 0, _particle_taa_idle = 0;
    std::vector<ParticleSprite3D> _weather_sprites; // the weather's, made each render
    std::vector<WeatherBatch3D> _weather_batches;
    std::vector<f32> _weather_key, _weather_key_now; // what _weather_sprites were made from (and this render's)
    std::vector<std::pair<f32, u32>> _particle_keys,
        _particle_scratch;            // render()'s scratch: a sprite's depth and its index (and the sort's)
    std::vector<u32> _particle_order; // the sprites to write, batch after batch in draw order
    std::vector<const ParticleSprite3D*>
        _particle_source; // and where each batch's sprites are (a scene's or the weather's)
    bool _fog_available = false;
    bool _sky_available = false;
    bool _sky_env_available = false;
    bool _fog_warned = false;
    bool _sky_warned = false;
    // The environment made from the sky (Lights3D::sky_lights_scene), shared by the renderer's views, the sky
    // parameters it was made from, the renders since it was, and how many times it has been made.
    std::shared_ptr<GpuEnvironment3D> _sky_env;
    std::array<f32, 16> _sky_key{};
    // The fog's table of the sky's light (Fog3D::colour_from_sky), and what it was made for.
    sky_model::FogTable3D _fog_table;
    u32 _sky_env_age = 0;
    u32 _sky_env_generations = 0;
    // Skinned copies (Scene3D::draw_skinned): the vertex shaders that pose the vertex by its joints, with the same
    // varyings. Absent (and skinned copies not drawn, said once) if they cannot be made.
    GpuShader _mesh_skinned_vertex_shader;             // mesh_skinned.vert
    GpuShader _mesh_skinned_velocity_vertex_shader;    // mesh_skinned_velocity.vert
    GpuShader _shadow_skinned_vertex_shader;           // shadow_skinned.vert
    GpuShader _shadow_mask_skinned_vertex_shader;      // shadow_mask_skinned.vert
    GpuShader _prepass_skinned_vertex_shader;          // prepass_skinned.vert
    GpuShader _prepass_velocity_skinned_vertex_shader; // prepass_velocity_skinned.vert
    // The same for meshes with morph targets blended on the GPU (their previous positions too; optional).
    GpuShader _prepass_velocity_morph_vertex_shader;         // prepass_velocity_morph.vert
    GpuShader _prepass_velocity_morph_skinned_vertex_shader; // prepass_velocity_morph_skinned.vert
    bool _skinning_available = false;
    bool _skin_warned = false;          // skinned copies cannot be drawn
    std::shared_ptr<GpuBuffer> _joints; // the frame's joint matrices (scene, then overlay); grows
    std::shared_ptr<GpuBuffer>
        _joint_offsets;             // each copy's first matrix, a u32 in the places _instances has its copies; grows
    std::vector<u32> _skin_ordered; // render()'s scratch: the offsets in the instances' order
    // Temporal anti-aliasing with skinned copies: last frame's joint matrices (the view's record, uploaded whole) and
    // where each copy's own start there, in the places _instances has the copies (~0: none).
    std::shared_ptr<GpuBuffer> _previous_joints, _previous_joint_offsets;
    std::vector<u32> _taa_prev_joint;    // match_copies' answer a copy (flat, as _taa_prev)
    std::vector<u32> _taa_past;          // and the copy's place in last frame's record (~0: none)
    std::vector<u32> _skin_prev_ordered; // render()'s scratch: the same in the instances' order
    // The main pass's one-sample depth (_taa_depth) can be sampled: kept for the resolve, which takes the velocity of
    // the nearest surface at an edge (the overlay's in front, as its slice of the depth range puts it).
    bool _taa_depth_sampled = false;
    // MotionBlur3D: motion_blur_prepare/_tiles/_neighbours.comp and motion_blur.comp (the gather).
    SDL_GPUComputePipeline* _blur_prepare_pipeline = nullptr;
    SDL_GPUComputePipeline* _blur_tiles_pipeline = nullptr;
    SDL_GPUComputePipeline* _blur_neighbours_pipeline = nullptr;
    SDL_GPUComputePipeline* _blur_gather_pipeline = nullptr;
    bool _motion_blur_warned = false;     // asked for where it cannot run (the device)
    bool _motion_blur_taa_warned = false; // asked for without Scene3D::taa
    // DepthOfField3D: dof_focus/_prepare/_tiles/_spread/_gather/_combine.comp.
    SDL_GPUComputePipeline* _dof_focus_pipeline = nullptr;
    SDL_GPUComputePipeline* _dof_prepare_pipeline = nullptr;
    SDL_GPUComputePipeline* _dof_tiles_pipeline = nullptr;
    SDL_GPUComputePipeline* _dof_spread_pipeline = nullptr;
    SDL_GPUComputePipeline* _dof_gather_pipeline = nullptr;
    SDL_GPUComputePipeline* _dof_combine_pipeline = nullptr;
    bool _dof_warned = false; // asked for where it cannot run (the device)
    // Subsurface scattering: subsurface_scatter.comp and subsurface_combine.frag.
    SDL_GPUComputePipeline* _sss_scatter_pipeline = nullptr;
    GpuShader _sss_combine_shader;
    bool _effects_float_warned = false; // camera effects asked for in a view that is neither HDR nor temporally
                                        // anti-aliased (no float picture)
    // The main pass writes velocity when temporal anti-aliasing has no other use for a pre-pass.
    bool _taa_warned = false;
    bool _taa_prepass_warned = false;
    SDL_GPUComputePipeline* _taa_pipeline = nullptr;         // taa.comp
    SDL_GPUComputePipeline* _taau_pipeline = nullptr;        // reconstruction from render-resolution inputs
    SDL_GPUComputePipeline* _taau_output_pipeline = nullptr; // dense history to output, with optional sharpening
    std::shared_ptr<GpuBuffer> _previous;                    // last frame's matrix of each copy in _instances; grows
    std::vector<Mat4f> _taa_prev;                            // render()'s scratch: a matrix per copy of the scene
    std::vector<Mat4f> _taa_ordered;                         // and per copy in _instances
    struct CopyRef {
        u32 slot = 0;                        // a draw's first copy among its group's in the view's record,
        u32 past = 0;                        // and where its place was last frame (~0: no same-sized group then)
        u32 effect = ~0u, past_effect = ~0u; // compact transparent-only records
    };
    std::vector<u32> _taa_matched;       // previous history slot per current grouped copy (~0 when new)
    std::vector<CopyRef> _taa_copy_refs; // match_copies' scratch, kept between frames:
    std::vector<u32> _taa_group_table;   // the groups by key,
    std::vector<u32> _taa_group_of;      // each draw's group,
    std::vector<u8> _taa_slow;           // and a byte a copy: not settled by the fast path
    struct CopyGroup {                   // a mesh's copies in a scene (blended ones: with one look)
        u64 key;
        u32 first, count, past_first, past_count;
        u32 effect_first = ~0u, past_effect_first = ~0u;
        bool transparent = false;
        bool grid_made = false;
        f32 cell = 1.0f;
        std::unordered_multimap<u64, u32> grid; // last frame's copies' centres by cell (made only if needed)
    };
    std::vector<CopyGroup> _taa_groups;
    std::vector<u32> _taa_blended; // the refs whose look is in their group's key: it may change while the refs stay
    u64 _taa_groups_refs = 0;      // the _refs_serial the groups were made for,
    u64 _taa_grouping = 0;         // their own number (never used again),
    u64 _taa_settled = 0;          // and that of the groups whose still copies the scratch above holds settled
    // Ambient occlusion needs these formats and two compute pipelines; where
    // the device lacks one it is off (a line in the log the first time it is asked for).
    SDL_GPUTextureFormat _ao_depth_format = SDL_GPU_TEXTUREFORMAT_INVALID; // depth that can be sampled
    // Fog3D::volumetric's.
    SDL_GPUComputePipeline* _fog_volume_pipeline = nullptr;           // fog_volume.comp
    SDL_GPUComputePipeline* _fog_volume_integrate_pipeline = nullptr; // fog_volume_integrate.comp
    SDL_GPUComputePipeline* _fog_volume_depth_pipeline = nullptr;     // fog_volume_depth.comp
    GpuShader _fog_volume_apply_shader;                               // fog_volume_apply.frag
    std::shared_ptr<GpuBuffer> _fog_lights;                           // fog_volume.comp's FogLights
    GpuTexture _no_fog_volume; // 1 x 1 x 1: the fog variants' uFogVolume without a volume
    // Scene3D::clouds': the noise (made once, on first use: cloud_noise.comp), the walk, the blend and the drawing.
    SDL_GPUComputePipeline* _cloud_noise_pipeline = nullptr;    // cloud_noise.comp
    SDL_GPUComputePipeline* _clouds_trace_pipeline = nullptr;   // clouds_trace.comp
    SDL_GPUComputePipeline* _clouds_resolve_pipeline = nullptr; // clouds_resolve.comp
    SDL_GPUComputePipeline* _probe_copy_pipeline = nullptr;     // probe_copies.comp
    SDL_GPUComputePipeline* _cloud_shadow_pipeline = nullptr;   // cloud_shadow.comp
    SDL_GPUComputePipeline* _cloud_screen_pipeline = nullptr;   // cloud_shadow_screen.comp
    GpuShader _clouds_apply_shader;                             // clouds_apply.frag
    GpuShader _clouds_env_shader;                               // clouds_env.frag (the clouds in the sky's light)
    std::array<f32, 12> _sky_env_clouds{};                      // what the sky's panorama's clouds were made from
    const void* _sky_env_weather = nullptr;                     // and their coverage map (the game's, or none)
    GpuTexture _cloud_shape, _cloud_detail;                     // RGBA8 volumes (cloud_model's sizes)
    GpuTexture _cloud_weather; // the default coverage map, RGBA8 (cloud_weather.comp: Clouds3D::weather_map unset)
    SDL_GPUComputePipeline* _cloud_weather_pipeline = nullptr; // cloud_weather.comp
    SDL_GPUSampler* _cloud_sampler = nullptr;                  // linear, repeating in all three directions
    sky_model::AmbientLight3D _cloud_ambient;                  // the sky's light from above and below
    bool _clouds_warned = false;

    bool _prepass_available = false;
    bool _tried_upsample = false, _tried_ao_chain = false, _tried_joint_blur = false, _tried_joint_chain = false;
    bool _tried_clouds = false;
    bool _tried_fog_sun = false, _tried_fog_volume = false, _tried_ssr = false;
    bool _tried_morph = false, _tried_probe_copy = false, _tried_filter = false, _tried_panorama = false;
    bool _ao_warned = false;
    bool _contact_warned = false;
    SDL_GPUComputePipeline* _contact_blur_pipeline = nullptr;       // R8 contact blur (AO holds two channels)
    SDL_GPUComputePipeline* _contact_blur_chain_pipeline = nullptr; // optional linear-depth variant
    SDL_GPUComputePipeline* _contact_pipeline = nullptr;            // contact.comp
    SDL_GPUComputePipeline* _fog_sun_pipeline = nullptr;            // fog_sun.comp (Fog3D::sun_shadows)
    GpuShader _fog_sun_apply_shader;                                // fog_sun_apply.frag
    SDL_GPUComputePipeline* _gtao_pipeline = nullptr;               // gtao.comp
    SDL_GPUComputePipeline* _gtao_chain_pipeline = nullptr;         // gtao_chain.comp (optional: gtao.comp without)
    SDL_GPUComputePipeline* _ao_chain_pipeline = nullptr;           // ao_depth_chain.comp
    SDL_GPUComputePipeline* _ao_blur_chain_pipeline = nullptr;      // ao_blur_chain.comp (optional)
    SDL_GPUComputePipeline* _ao_blur_both_chain_pipeline = nullptr; // ao_blur_both_chain.comp (optional)
    SDL_GPUComputePipeline* _ao_blur_pipeline = nullptr;            // ao_blur.comp
    SDL_GPUComputePipeline* _ao_upsample_pipeline = nullptr;        // ao_upsample.comp (optional)
    SDL_GPUComputePipeline* _ao_blur_both_pipeline =
        nullptr; // ao_blur_both.comp: both features' blur in one dispatch (optional)
    // The shadow map's cache (Lights3D::cache_shadows): what the map was last drawn from, so that the pass is skipped
    // when this render's would come out the same (shadow_unchanged / shadow_drawn). `key` is every number the pass is a
    // function of except the casters' copies (camera, sun, area, cascade fit, frusta, levels of detail, each caster's
    // mesh and material); `copies` is a snapshot of the casters' MeshInstances, taken only once two renders in a row
    // agree on the key and a sample of the copies (a scene that moves never copies anything). `valid`: `copies` is
    // exactly what the map holds.
    struct ShadowCache {
        std::vector<u8> key, prev_key, scratch;
        u64 sample = 0, prev_sample = 0, now = 0;
        std::vector<u8> copies;
        bool valid = false;
        bool eligible = false; // this render's pass can be cached on
        u32 backoff = 0;       // renders to wait before copying again after a snapshot that did not hold
        // Once valid, what says nothing changed without comparing every caster and copy again: the key's part before
        // the casters (`head` of `scratch`'s bytes this render), the scenes' identities and revisions with every mesh's
        // shape (fast_revisions), and the casters whose part of the key can change with none of those (a batch's
        // copies, a cut-out's picture, a surface's time): which ones (by place in _refs and draw) and their bytes.
        std::size_t head = 0;
        bool head_only = false;       // this render's key stopped at the head (it differed from the last render's)
        bool after_head_only = false; // and the last render's did
        bool fast = false;
        std::vector<u8> fast_head, watched, watched_now;
        std::vector<u64> fast_revisions, revisions_now;
        std::vector<std::pair<u32, const void*>> watch;
        std::size_t fast_refs = 0;
    } _shadow_cache;
    // The subsurface materials' profiles of a few scenes (setup_frame), by their draws' identity and revision.
    struct SubsurfaceScan {
        u64 identity = 0, revision = ~u64{0};
        std::array<LinearRgb, 16> profiles{};
        u32 count = 0;
    };
    std::array<SubsurfaceScan, 4> _sss_scans{};
    u32 _sss_scan_next = 0;
    u64 _shadow_revision = 0;
    u64 _shadow_generation = 0; // changes whenever _shadow_map is made again
    u64 _mesh_contents = 0;     // changes whenever any mesh's shape does (each one's GpuMesh3D::content)
    u64 _next_mesh_serial = 1;
    template <class Consume> bool visit_shadow_copy_bytes(Consume&& consume) const;
    bool shadow_unchanged(FrameCtx& ctx);
    void shadow_drawn(FrameCtx& ctx, bool complete);
    bool shadow_revisions(const FrameCtx& ctx, std::vector<u64>& out) const;
    bool shadow_watched(const FrameCtx& ctx, const DrawRef& ref, std::vector<u8>& out);
    void shadow_fast_record(const FrameCtx& ctx);
    bool shadow_fast_hit(const FrameCtx& ctx);
    bool _chain_ready = false; // the occlusion built the linear depth chain this render: the blurs read it
    SDL_GPUSampler* _point_sampler = nullptr;             // texel by texel, for compute
    SDL_GPUSampler* _compare_sampler = nullptr;           // the shadow map's
    SDL_GPUSampler* _environment_sampler = nullptr;       // wraps round, clamps at the poles, mipmapped
    SDL_GPUComputePipeline* _filter_pipeline = nullptr;   // env_filter.comp
    SDL_GPUComputePipeline* _panorama_pipeline = nullptr; // probe_panorama.comp
    SDL_GPUComputePipeline* _ssr_pipeline = nullptr;      // ssr_trace.comp
    // While a capture renders with a view's global illumination borrowed (capture_reflection): that view, whose probes
    // light it, untouched (no GI scene or probes of the capture's own).
    const GpuView3D* _gi_borrowed = nullptr;
    // While a render lit by another view (render_lit_by) whose GI has no light yet: the scene's GI is not drawn (none
    // of the view's own is made either).
    bool _gi_off = false;
    // Both for one render, given back on every way out of it (an allocation that fails throws).
    struct GiBorrow {
        GpuRenderer3D& renderer;
        const GpuView3D* before;
        bool before_off;
        GiBorrow(GpuRenderer3D& r, const GpuView3D* lender, bool off)
            : renderer(r), before(r._gi_borrowed), before_off(r._gi_off) {
            r._gi_borrowed = lender;
            r._gi_off = off;
        }
        ~GiBorrow() {
            renderer._gi_borrowed = before;
            renderer._gi_off = before_off;
        }
        GiBorrow(const GiBorrow&) = delete;
        GiBorrow& operator=(const GiBorrow&) = delete;
    };
    SDL_GPUComputePipeline* _ssr_pyramid_pipeline = nullptr; // ssr_pyramid.comp
    std::shared_ptr<GpuBuffer> _ssr_dummy;                   // bound where a light variant reads no reflections
    // The reflection array (prepare_reflections): equirectangular layers the environment's specular size (or 256 x
    // 128 without one), a level a roughness; layer 0 the environment's, then one a probe. What each holds.
    GpuTexture _reflections;
    u32 _reflection_levels = 0;
    const GpuEnvironment3D* _reflection_environment = nullptr;
    u64 _reflection_environment_generation = 0;
    struct ReflectionLayer {
        std::weak_ptr<IReflectionCaptureBackend3D> capture;
        u64 generation = 0; // the capture's, when filtered here (0: nothing)
        u64 used = 0;       // the render it was last read by
    };
    std::array<ReflectionLayer, max_reflection_probes3d> _reflection_layers{};
    u64 _reflection_renders = 0;
    GpuTexture _shadow_map;
    u32 _shadow_size = 0;
    u32 _shadow_layers = 0;
    u32 _shadow_layers_limit = max_shadow_cascades + max_portal_sun_maps; // lowered on allocation failure
    GpuTexture _no_shadow;                                                // 1 x 1, all far: every comparison lit
    Texture _white_maps; // 1 x 1, one white layer: graph maps for a surface whose material has none
    // P3b. The local array: a layer a spot light's map and six a point light's, `_local_side` texels a side (a light
    // draws into a corner of it); the moon's cascades are an array of their own. `_*_generation` changes when one is
    // made again (nothing cached is in it).
    GpuTexture _local_map;
    // Same dimensions/coordinates as the stock spot/point atlas. Opaque rigid
    // depth is retained here; its restore always writes the complete live map.
    GpuTexture _local_static_map;
    u64 _local_static_generation = 0, _local_static_attempt = 0;
    u32 _local_static_idle = 0;
    u32 _local_side = 0, _local_layers = 0; // the maps are packed into its layers (pack_local_maps)
    u64 _local_generation = 0;
    u32 _local_idle = 0;
    u32 _local_smaller = 0; // renders in a row the lights with maps needed a smaller side than the array's
    GpuTexture _moon_map;
    u32 _moon_side = 0, _moon_layers = 0;
    u64 _moon_generation = 0;
    // The GI's sun map (gi_sun_map_side a side, one layer): an orthographic view along the sun over the GI's area,
    // drawn as a local view (its own cache slot, gi_sun_cache), that the GI's light reads for its voxels' sunlight; its
    // matrix, depth bias (the map's depth units) and texel (world) for this render, and whether there is one.
    GpuTexture _gi_sun_map;
    u32 _gi_sun_side = 0;
    u64 _gi_sun_generation = 0;
    Mat4f _gi_sun_matrix{};
    f32 _gi_sun_bias = 0.0f, _gi_sun_texel = 0.0f;
    bool _gi_sun_on = false;
    u32 _moon_idle = 0;
    // Which light holds which slot, across renders, and the resolution each slot's light asked for when last chosen:
    // the maps of slots held by lights this render does not choose (another view's) are packed in the array too, so
    // that views taking turns keep each other's maps where they were (and cached).
    ShadowSlots3D _spot_slots, _point_slots;
    std::array<u32, max_spot_shadow_maps> _spot_slot_resolution{};
    std::array<u32, max_point_shadow_maps> _point_slot_resolution{};
    // What each layer (0..19 the local array, 20..23 the moon's) was last drawn from: the exact bytes of everything the
    // draw is a function of (the view, the casters' meshes and materials, their copies and poses), so a render whose
    // bytes are the same does not draw it again.
    struct LocalCache {
        std::vector<u8> payload;
        u64 revision = 0;
        bool fingerprinted = false;
        bool valid = false;
        bool compact = false; // payload describes immutable selections by their source/projection revisions
        // Where its map was drawn: entries another map was drawn over are gone (overwrite_local).
        enum class Array : u8 { Local, Moon, Gi, Sun } array = Array::Local;
        u32 layer = 0, x = 0, y = 0, size = 0;
    };
    // Forgets every map kept in a square of an array's layer, which is being drawn over (but `drawn`, what draws it).
    void overwrite_local(LocalCache::Array array, u32 layer, u32 x, u32 y, u32 size, const LocalCache* drawn);
    // Separate fingerprints for both clipped phases of each portal sun map, after the GI's sun map.
    std::array<LocalCache, portal_lamp_cache + 2 * max_spot_shadow_maps> _local_cache;
    struct LocalStaticCache {
        std::vector<u8> payload;
        u32 layer = 0, x = 0, y = 0, size = 0;
        u32 draws = 0, casters = 0; // what building it drew, and a map restored from it does not
        u64 triangles = 0;
        bool observed = false, valid = false;
    };
    std::array<LocalStaticCache, max_local_shadow_layers> _local_static_cache;
    std::vector<u8> _local_static_refs;
    bool _local_static_refs_valid = false; // follows the validated command/ref layout, not camera visibility
    // The local views' casters of this render: the union of their copies as GpuInstance3D, each view's lists of them
    // (u32), and the joint offsets of the posed ones.
    std::shared_ptr<GpuBuffer> _local_instances, _local_lists, _local_joint_offsets;
    // The light grid's buffers (build_light_grid): the lights (GridLight), and the cells then their lists of lights.
    std::shared_ptr<GpuBuffer> _grid_lights, _grid_cells;
    LightGridLists _grid_lists;
    std::vector<GridLight> _grid_light_scratch;
    std::vector<std::pair<Vec3f, f32>> _grid_sphere_scratch;
    std::vector<LightGridBox> _grid_box_scratch;
    bool _grid_warned = false;
    struct LocalEntry {
        u32 ref = 0, level = 0;
        u32 list_first = 0, count = 0;
        // A clustered mesh's copies: each has its own run of the compacted indices (the cut as the light's map sees
        // it), in `_local_runs` from `run_first`, one for each copy in the list.
        bool clustered = false;
        u32 run_first = 0;
    };
    struct LocalView {
        Mat4f view_projection{};
        GpuFrustum frustum{};
        GpuFrustum slice{}; // the moon's: the camera's view of this cascade's depth range
        SDL_GPUTexture* texture = nullptr;
        u32 layer = 0; // in its array
        u32 cache = 0; // its _local_cache index
        u32 size = 0;  // the viewport's side
        // Packed with others into its layer (the renderer's own local maps): its square's corner, cleared alone.
        u32 x = 0, y = 0;
        bool packed = false;
        bool moon = false;
        bool gi_sun = false; // the GI's sun map: every caster over the GI's area, whatever the camera sees
        bool portal_sun = false, append_depth = false;
        Vec4f clip{0, 0, 0, 1};
        bool single_map = false; // a moon's lone map over the whole area (no slice test)
        Vec3f down{};            // the moon's light's way
        Vec3f centre{};          // a sphere that holds all that can cast into it (a spot's or point light's reach)
        f32 radius = 0.0f;
        bool bounded = false;
        // What a clustered mesh's cut is judged from (the light's eye and axis, the pixels a unit spans, the near
        // plane).
        Vec3f eye{}, axis{0.0f, 0.0f, -1.0f};
        f32 per_unit = 1.0f, near_plane = 0.1f;
        u32 kind = 0;       // 0 a spot, 1 a face of a point light's cube, 2 the moon
        u32 owner = 0;      // the light's index in the scene
        bool wanted = true; // a face of a cube no visible surface falls in is not drawn
        bool cached = false;
        bool drawn = false;
        bool static_cached = false, static_build = false;
        bool static_skipped = false; // its unchanged copies are in the saved depth only, not in its entries
        u32 entry_first = 0, entry_count = 0;
    };
    struct LocalGatherKey {
        u64 scene = 0, revision = 0;
        u32 refs = 0, kind = 0;
        Mat4f projection{};
        GpuFrustum frustum{};
        Vec3f centre{};
        f32 radius = 0;
        bool bounded = false;
        bool culled = true;
    };
    struct LocalGatherCache {
        LocalGatherKey key;
        std::weak_ptr<const u64> lifetime;
        u32 slot = ~0u;
        u64 frame = 0, tests = 0;
        bool observed = false, valid = false;
        bool rigid = false;             // every saved direct row has immutable opaque depth inputs
        std::optional<u64> fog_casters; // content of those rows, independent of retention and map slots
        struct Row {
            u32 ref, first, count;
        };
        std::vector<Row> rows;
        std::vector<u32> copies;
        std::vector<u64> sort_keys;
        std::vector<u8> sort_order;
        std::vector<u16> sort_counts;
        // Full static locality windows before the first live row can be
        // replayed as merged commands plus source-table indices.
        struct Program {
            struct Group {
                u32 ref, batch; // first source occurrence, exact runtime representative
            };
            struct Entry {
                u32 ref, first, count, group;
            };
            u32 rows = 0;
            std::vector<Group> groups;
            std::vector<Entry> entries;
            std::vector<u32> copies;
            u64 bytes() const {
                return groups.capacity() * sizeof(Group) + entries.capacity() * sizeof(Entry) +
                       copies.capacity() * sizeof(u32);
            }
        } program;
        u64 bytes() const {
            return rows.capacity() * sizeof(Row) + copies.capacity() * sizeof(u32) +
                   sort_keys.capacity() * sizeof(u64) + sort_order.capacity() + sort_counts.capacity() * sizeof(u16) +
                   program.bytes();
        }
    };
    // CPU payload is bounded independently of GPU instance/map retention. Empty
    // probes admit only projections that remain unchanged across two renders.
    std::array<LocalGatherCache, 64> _local_gather_cache;
    u64 _local_gather_bytes = 0;
    void clear_local_gather(LocalGatherCache& cache);
    void trim_local_gather(u64 budget);
    static bool same_local_gather_key(const LocalGatherKey& a, const LocalGatherKey& b);
    LocalGatherCache* local_gather_plan(const FrameCtx& ctx, const LocalView& view, u32 refs, bool& ready);
    std::vector<LocalView> _local_views;
    std::vector<LocalEntry> _local_entries;
    std::vector<LocalEntry> _local_batch_entries;
    struct LocalSpan {
        const u32* copies;
        u32 count, base;
    };
    std::vector<LocalSpan> _local_spans;
    std::vector<u32> _local_batch_slots, _local_batch_destinations;
    struct LocalRecord {
        SDL_GPUGraphicsPipeline* pipeline;
        SDL_GPUBuffer* instances;
        const GpuMesh3D* mesh;
        u32 index_count, first_index;
        bool compact;
    };
    std::vector<u32> _local_record_refs;
    std::vector<LocalRecord> _local_records;       // refreshed per recording call; no persistent source/pipeline cache
    std::vector<u32> _local_list;                  // the lists, as uploaded
    std::vector<u32> _local_selection_list;        // live selections; independent of the final GPU list
    std::vector<u32> _local_batch_refs;            // each ref's compatible depth-draw representative
    std::vector<std::array<u32, 2>> _local_copies; // the union's (ref, copy), packed directly into upload memory
    std::vector<u32> _local_joint_list;
    std::vector<std::array<u32, 2>> _local_runs; // a clustered copy's (first index, count) in _local_cluster_indices
    std::vector<u32> _local_cluster_indices;     // the compacted indices of the clusters each local view's cut chose
    std::shared_ptr<GpuBuffer> _local_index_buffer;
    std::vector<Vec4f>
        _world_spheres;             // uncached local casters only; DrawRef::sphere_first addresses this compact scratch
    std::vector<u32> _local_slot;   // each copy's place in the union (~0: none yet)
    std::vector<u8> _local_payload; // scratch
    bool _no_shadow_cleared = false;
    // Samplers for materials' textures by filter, wrap, anisotropy and mip bias (made on first use). The mipmapped ones
    // read with _anisotropy and _lod_bias: this render's Scene3D::anisotropy and ::texture_lod_bias (in sixteenths of
    // a level), clamped.
    SDL_GPUSampler* sampler_for(const GpuTextureBackend& texture, Wrap3D u, Wrap3D v,
                                std::optional<TextureSampler3D> sampler = {});
    std::unordered_map<u32, SDL_GPUSampler*> _samplers;
    u32 _anisotropy = 1;
    i32 _lod_bias = 0;
    std::vector<std::shared_ptr<GpuMaterialShader3D>> _material_shaders;
    std::vector<std::shared_ptr<GpuSurfaceShader3D>> _surface_shaders; // kept, as _material_shaders
    std::shared_ptr<GpuBuffer> _instances;                             // grows
    std::shared_ptr<GpuBuffer> _caster_lists; // the cascades' lists of copies (indices into _instances); grows
    std::array<f32, 256> _srgb_to_linear{};

    // render()'s scratch, kept between frames.
    struct DrawRef {
        const Scene3D::Draw* draw = nullptr;
        const MeshInstance3D* instances = nullptr; // the draw's first
        const GpuMesh3D* mesh = nullptr;
        u32 scene = 0;                       // 0 the scene, 1 its overlay
        u32 copies = 0;                      // draw->count, validated with the layout, hot in temporal matching
        const GpuFrustum* frustum = nullptr; // null: not culled
        bool caster = false;                 // drawn into the shadow map
        Vec3f center{};                      // the mesh's bounding sphere
        f32 radius = 0.0f;
        u32* cascade_first = nullptr; // active per-cascade outputs in _ref_results
        u32* cascade_count = nullptr;
        // With levels of detail (Scene3D::lod, a mesh with levels): the copies are grouped by the level each is
        // drawn at, and within a level the seen ones come first, then the sun's. `levels` is 1 without, and then
        // all of this is the run above (level_first[0] == out_first, level_seen[0] == out_count, ...).
        u32 levels = 1;
        // Per-view outputs live together in the dense result words. A single
        // level already has aggregate first/seen/extra; only multiple levels
        // need three separate aggregate words before their per-level arrays.
        u32* output_words() const { return level_first - (levels > 1 ? 3 : 0); }
        u32& out_first() const { return output_words()[0]; }
        u32& out_count() const { return output_words()[1]; }
        u32& out_extra() const { return output_words()[2]; }
        u32* level_first = nullptr;
        u32* level_seen = nullptr;
        u32* level_extra = nullptr;
        struct LevelRows {
            u32* words = nullptr;
            u32 levels = 0;
            std::span<u32> operator[](u32 row) const { return {words + row * levels, levels}; }
        };
        // Each active cascade's list is in runs by level.
        LevelRows cascade_level_first, cascade_level_count;
        // A mesh with clusters, cut by Scene3D::lod this render: its copies are drawn one by one from the frame's
        // compacted indices (`levels` is 1: the copies keep to the seen-then-sun order).
        bool clustered = false;
        u32 job_first = 0, job_count = 0; // the GPU cut's copies of it: a run of the job table
        u32 hist_first = 0; // with Lod3D::occlusion: where its copies' clusters start in the view's history
        // Skinned copies (Scene3D::draw_skinned): each copy's first matrix in the scene's joints (indexed as
        // `instances`), the scene's matrices, and where the scene's start in the frame's joint buffer. `center` and
        // `radius` are then only a start: a copy's own bound comes from its pose.
        bool skinned = false;
        bool batch = false;      // immutable submission kind, reused with the validated ref layout
        bool subsurface = false; // subsurface_material(draw->material), as the ref layout was made (a live material's
                                 // draw is never direct: it is not read for one)
        bool retainable = false; // scene_retention_eligible, as the ref layout was made (its inputs are the layout's)
        // Its sun-shadow pipeline (sun_kind_of): 1 one-sided, 2 cut out, 4 skinned, 8 unclipped, 16 a surface shader's.
        u8 sun_kind = 0;
        bool live = false; // Draw::material_live (once live, always: its material is read each render instead)
        const u32* skin_first = nullptr;
        const Mat4f* joints = nullptr;
        u32 joint_base = 0;
        u32 group_first = 0, group_count = 0; // in _cull_groups, preserved through draw merging
        u32 retained = ~0u;                   // bounded retained-table cache entry, or immediate path
        u32 retained_first = 0;               // direct draws share a scene table; explicit batches start at zero
        bool direct = false;                  // this render reads an immutable direct-scene table
        u32 prepared_first = 0;
        const GpuInstance3D* prepared_records = nullptr;
        const f32* prepared_scales = nullptr;
        const Vec4f* cached_spheres = nullptr; // stable CPU bounds from a resident table, one level only
        u32 sphere_first = 0;                  // uncached local casters' start in _world_spheres
    };
    // One layout only, reusing the existing draw/piece/task arrays. The key stores no
    // owning scene handles; check it before dereferencing any previous draw pointer.
    struct PreparedKey {
        const Scene3D* scene = nullptr;
        const Scene3D::Draw* draws = nullptr;
        const MeshInstance3D* instances = nullptr;
        std::size_t count = 0;
        u64 identity = 0, revision = 0;
        bool operator==(const PreparedKey&) const = default;
    };
    struct DrawBindingKey {
        std::array<const ITextureBackend*, 6> textures{}; // the five maps, then Material3D::graph_maps
        Wrap3D u{}, v{};
        decltype(Material3D::texture_samplers) sampling{};
        bool operator==(const DrawBindingKey&) const = default;
    };
    struct DrawCommand {
        MaterialPipeline selection{};
        MaterialUniforms uniforms{};
        SDL_GPUGraphicsPipeline* pipeline = nullptr;
        u64 pipeline_key = ~0ull, pipeline_revision = 0;
        u32 binding = ~0u;
        bool opaque_span = false; // no row of the compiled material span can request a cutout
    };
    std::array<PreparedKey, 2> _draw_plan_keys{};
    std::vector<DrawCommand> _draw_commands;
    std::vector<DrawBindingKey> _draw_bindings;
    std::vector<u32> _draw_order;
    // Contiguous ranges in the source order with identical main-pass ordering
    // and material-table compatibility. Visibility and retention stay live.
    struct DrawSpan {
        u32 first, count;
        u8 scene;
        Pass pass;
        bool decals, materials;
    };
    std::vector<DrawSpan> _draw_spans;
    // The plans of the scenes drawn before this one in the frame, waiting for theirs to be drawn again.
    struct ParkedPlan {
        std::array<PreparedKey, 2> keys{};
        bool valid = false;
        std::vector<DrawCommand> commands;
        std::vector<DrawBindingKey> bindings;
        std::vector<u32> order;
        std::vector<DrawSpan> spans;
        u64 used = 0;
    };
    std::array<ParkedPlan, 3> _draw_plans_parked;
    u64 _draw_plan_use = 0;
    bool _draw_plan_valid = false;
    u64 draw_plan_bytes() const;
    // True when a previously seen scene changed commands and can batch its immediate draws.
    bool prepare_draw_plan(FrameCtx& ctx);
    DrawCommand* main_command(FrameCtx& ctx, u32 ref, bool materials);
    // A main-pass draw's baked lighting variant (BakedVariant): Off without the scene's bake, for the overlay, and for
    // what reads no light or reads it its own way (unlit, wireframe, custom and surface shaders).
    BakedVariant baked_variant(const FrameCtx& ctx, const DrawRef& ref) const;
    BakedVariant baked_variant(const DrawRef& ref, bool velocity) const;
    // The scene's baked lighting where it can be drawn (ctx.baked; none: nullptr), set before the lights are chosen.
    const GpuBakedLighting3D* baked_lighting(const Scene3D& scene) const;
    // Whether nothing in a scene with a bake would read the GI (its every lit material has baked variants).
    bool gi_unread(const Scene3D& scene) const;
    bool prepare_main_indices(FrameCtx& ctx, u32 streamed_rows = 0);
    void emit_draw_span(FrameCtx& ctx, const DrawSpan& span, bool materials);
    void retain_draw_materials(FrameCtx& ctx);
    struct DrawMaterials {
        u64 scene = 0, revision = 0, upload_frame = ~0ull, used_frame = 0;
        std::weak_ptr<const u64> lifetime;
        std::shared_ptr<GpuBuffer> buffer;
        // Surface shaders' parameters, surface_param_count3d floats a copy beside `buffer`'s records: only for a
        // scene that has them.
        std::shared_ptr<GpuBuffer> surface;
        bool valid = false;
    };
    std::array<DrawMaterials, 8> _draw_material_tables;
    u64 _draw_material_bytes = 0;         // records, held to the budget
    u64 _draw_material_surface_bytes = 0; // surface parameters, beside them
    std::array<u32, 2> _draw_material_slots{~0u, ~0u};
    std::vector<u32> _main_draw_list;
    std::shared_ptr<GpuBuffer> _main_draw_indices;
    // Exact structural validation across clear()/resubmission. Weak mesh owners
    // prevent pointer-reuse mistakes without keeping removed assets resident.
    struct PreparedDraw {
        std::weak_ptr<IMeshBackend3D> mesh;
        Bounds3D bounds;
        u64 batch = 0;
        u32 first = 0, count = 0, skin_first = 0, group_first = 0, group_count = 0;
        bool skinned = false;
    };
    static_assert(sizeof(PreparedDraw) <= 96);
    std::vector<PreparedDraw> _prepared_draws;            // <=8192 descriptors, never instance records
    std::vector<Scene3D::InstanceGroup> _prepared_groups; // <=4096 streamed groups
    struct PreparedBatch {
        u32 ref;
        u64 revision;
    };
    std::array<PreparedKey, 2> _prepared_keys{};
    // Stable draw inputs need no per-render reset/rebind. Frustum storage stays
    // here while its current planes refresh; only batch/skin/group refs update
    // live. Keys include command revisions, even after structural layout reuse.
    std::array<GpuFrustum, 2> _ref_frustums{}, _ref_whole_frustums{};
    std::array<PreparedKey, 2> _ref_update_keys{};
    std::vector<u32> _live_ref_updates;
    std::array<std::vector<u32>, 2> _direct_ref_updates;
    std::array<bool, 2> _ref_update_cull{};
    bool _ref_update_valid = false, _ref_update_shadows = false;
    std::array<u32, 2> _direct_bound_slots{~0u, ~0u};
    std::array<const Vec4f*, 2> _direct_bound_spheres{};
    std::array<bool, 2> _direct_bound_taa{}; // (the refs a table binds depend on TAA: taa_retainable)

    struct PreviousRange {
        u32 table, row, flat, count; // table destination and corresponding range in _taa_prev
    };
    std::vector<PreviousRange> _previous_work;
    // Baked probes once a copy (Scene3D::baked_probes_per_copy): the frame's streamed copies' spheres and light (by
    // their place in _instances), the retained tables' spheres to make theirs from, the dispatches this render owes
    // (probe_copies_pass), and a buffer with no copy in it (each pixel takes the probes).
    std::vector<Vec4f> _probe_spheres, _probe_table_spheres;
    std::shared_ptr<GpuBuffer> _probe_sphere_buffer, _probe_table_sphere_buffer, _probe_copy_buffer, _probe_copy_dummy;
    struct ProbeCopyJob {
        SDL_GPUBuffer* out = nullptr;
        u32 table = ~0u; // the retained table's (~0: the streamed copies')
        u32 first = 0, rows = 0;
    };
    std::vector<ProbeCopyJob> _probe_jobs;
    bool _probe_copies_streamed = false;
    void probe_copies_pass(FrameCtx& ctx);
    SDL_GPUBuffer* probe_copies_for(const FrameCtx& ctx, const DrawRef& ref) const;
    u64 _retained_previous_bytes = 0;
    // Admission history is independent of the bounded draw-layout cache.
    // The scenes last looked at for a table of their records (identity, layout revision): one is made for a scene seen
    // twice unchanged, whatever others were drawn between.
    std::array<std::array<u64, 2>, 8> _direct_seen{};
    u32 _direct_seen_next = 0;
    std::vector<PreparedBatch> _prepared_batches; // <=128 entries, not per copy
    bool _prepared_valid = false;
    u32 _prepared_total = 0;
    // A table per batch and material colour (two views or two draws of a batch in different colours keep one each).
    struct RetainedTable {
        u64 id = 0, revision = 0, claimed = 0, upload_frame = ~0ull;
        u64 frame = 0, used = 0; // the _retained_frames it was last claimed in, and the claim's place in
                                 // _retained_claims (eviction's order)
        u64 serial = ~0ull,
            layout = 0; // the GPU frame (submission) it was last claimed in; the batch layout_revision it holds
        LinearColor color{};
        std::weak_ptr<const void> lifetime;
        std::weak_ptr<const u64> scene_lifetime;
        bool direct = false;
        u32 direct_instances = 0;
        std::shared_ptr<GpuBuffer> buffer; // null: a free entry (evicted), dropped at the next collection
        u64 bounds_revision = 0;
        std::vector<Vec4f>
            bounds; // one of a batch's tables holds them; at most 1/8 of the live GPU-table budget (4 MiB total)
        // Under temporal anti-aliasing: each row's matrix of the frame before (as the copy matching found it for the
        // view being drawn: uploaded, cycled, by each render that draws the table's copies), 64 bytes a row.
        std::shared_ptr<GpuBuffer> previous;
        // With baked probes taken once a copy (Scene3D::baked_probes_per_copy): each row's (probe_copies.comp, 64 bytes
        // a row), made for the table's records at `probes_revision`, that bake and that size limit.
        std::shared_ptr<GpuBuffer> probes;
        u64 probes_revision = ~0ull;
        const void* probes_bake = nullptr;
        f32 probes_limit = -1.0f;
    };
    std::vector<RetainedTable> _retained;
    u64 _retained_epoch = 0, _retained_gc_frame = ~0ull, _retained_claims = 0;
    // Frame serials with a 3D render (counted at the collection): what "unused for a whole frame" counts in. A
    // read-back with no render between does not age the tables; a pick() or read-back between two renders of one app
    // frame does (each render then sees a new serial), which can cost an early eviction and re-upload under a full
    // budget, never a wrong picture.
    u64 _retained_frames = 0;
    u32 _retained_bytes = 0;
    // The largest batch/scene refused a table this GPU frame, and the room the next collection kept for it.
    struct RetainedWant {
        u64 id = 0, bytes = 0;
        std::weak_ptr<const void> lifetime;
        bool direct = false; // scene and batch identities have independent namespaces
    };
    RetainedWant _retained_wanted, _retained_reserved;
    std::vector<u32> _retained_victims;                          // scratch
    std::vector<InstanceBatch3D::ChangedRange> _retained_ranges; // an edited table's changed copies (scratch)
    std::vector<InstanceBatch3D::ChangedRange> _bounds_ranges;   // cache_instance_bounds' scratch
    std::vector<std::array<u32, 2>> _retained_spans;             // and their bytes in the table
    std::vector<u32> _retained_starts;                           // each range's first among the changed copies
    void drop_table(RetainedTable& table);
    bool make_room(u64 id, u64 bytes, bool active_too, RenderDebugStats3D& stats, bool direct = false);
    bool _retained_enabled = false;
    bool _bounds_cache_grew = false;
    bool _gpu_markers = false; // external GPU profiler labels, no fence scopes
    // ShaderFeature bits the main pass being recorded does without (0 outside it), and the sets asked for so far.
    u32 _shader_without = 0;
    std::vector<u32> _features_off_seen;
    u32 _bounds_cache_bytes = 0;
    std::shared_ptr<GpuBuffer> _spare_instances; // one recycled input buffer for copy-on-write roles
    std::vector<u32> _preparation_rows;
    u64 _instance_generation = 0, _local_instance_generation = 0, _joints_generation = 0, _offsets_generation = 0;
    std::vector<u32> _retained_visible;
    std::shared_ptr<GpuBuffer> _retained_indices;
    GpuInstance3D pack_instance(const MeshInstance3D& instance, LinearColor material,
                                DrawClip3D clip = DrawClip3D::camera) const;
    void retain_instances(DrawRef& ref, FrameCtx& ctx);
    static bool scene_retention_eligible(const DrawRef& ref);
    void retain_scene_instances(FrameCtx& ctx);
    void cache_instance_bounds(DrawRef& ref, RenderDebugStats3D& stats);
    struct CullGroup {
        u32 first = 0, end = 0; // relative to the draw
        u8 camera = 1;          // 0 outside, 1 partial, 2 inside
        u8 sun_mask = 0, sun_inside = 0;
        std::array<u8, max_shadow_cascades> sun_reach_planes{}, moon_reach_planes{};
        u64 local_mask = 0, local_radius_inside = 0; // a bit a local view
        std::array<u8, max_local_shadow_layers + max_shadow_cascades + 1> local_planes{};
    };
    struct Piece {
        u32 ref = 0;
        u32 begin = 0, end = 0; // its copies, within the draw
        u32 flat = 0;           // the first's place among all the frame's copies
        u32 group = ~0u;        // no group for unbounded gaps
        u32 resident_end = 0;   // a compiled contiguous run, within one worker task
        std::size_t result = 0; // active counters/offsets in _piece_results
    };
    static_assert(sizeof(Piece) <= 32);
    struct PieceResult {
        u32* words;
        u32 levels, cascades;
        u32& camera_tests() const { return words[0]; }
        u32& bounds_tests() const { return words[1]; }
        std::span<u32> seen() const { return {words + 2, levels}; }
        std::span<u32> extra() const { return {words + 2 + levels, levels}; }
        std::span<u32> out() const { return {words + 2 + 2 * levels, levels}; }
        std::span<u32> out_extra() const { return {words + 2 + 3 * levels, levels}; }
        std::span<u32> cascade(u32 k) const { return {words + 2 + (4 + k) * levels, levels}; }
        std::span<u32> cascade_out(u32 k) const { return {words + 2 + (4 + cascades + k) * levels, levels}; }
    };
    PieceResult piece_result(const Piece& piece) {
        return {_piece_results.data() + piece.result, _refs[piece.ref].levels, _piece_cascades};
    }
    // The cut through each cluster mesh's hierarchy, per copy (render3d/mesh_clusters3d.hpp): the clusters chosen, as
    // runs in one index buffer made for the frame. A copy has a run for the camera's passes (main, pre-pass, velocity,
    // pick: the clusters in the camera's view) and one for each shadow map (a cascade, or the one map): those in its
    // view; a run equal to an earlier one is that run.
    static constexpr u32 cluster_views = 1 + max_shadow_cascades;
    struct ClusterRun {
        u32 first = 0, count = 0; // in indices
    };
    struct ClusterJob {
        u32 ref = 0, copy = 0; // the draw, and the copy within it
        u32 slot = 0;          // its place in the instance buffer
        u8 visible = 0;        // _visible's bits
        u32 tested = 0;
        u32 scene_draw = 0; // the draw's index in its scene's draws()
        std::vector<SelectedCluster3D> picks;
        std::array<ClusterRun, cluster_views> runs{};
        std::array<u8, cluster_views> same_as{}; // 1 + the view this one repeats, 0 if none
    };
    std::vector<ClusterJob> _cluster_jobs;
    // The camera's view of `ref`'s clustered copies, from the passes `phase_parts` says (all, but in the pre-pass of
    // Lod3D::occlusion); `stats`, when given, counts them as the pre-pass's.
    template <typename Binder, typename Uniforms>
    void draw_cluster_copies(const DrawRef& ref, SDL_GPUCommandBuffer* commands, SDL_GPURenderPass* pass,
                             Binder& binder, Uniforms& u, RenderDebugStats3D* stats) const;
    // Lod3D::occlusion splits the pre-pass in two: `First` draws the opaque meshes and the first pass's clusters, from
    // which the pyramid is built; `Second` the second pass's. A mesh with a shader of its own (which may discard what
    // the pyramid would count as covered) is no occluder: it waits for `Second`, all of its clusters. `All` is every
    // other draw.
    enum class Phase : u8 { All, First, Second };
    Phase _phase = Phase::All;
    bool phase_skips(const DrawRef& ref) const;
    u32 phase_parts(const DrawRef& ref) const;
    std::vector<std::array<ClusterRun, cluster_views>> _cluster_runs; // by instance slot (the clustered copies')
    std::shared_ptr<GpuBuffer> _cluster_indices; // the frame's compacted indices (an index buffer); grows
    // Cuts every clustered copy this render sees and uploads the compacted indices (after cull_and_upload has placed
    // the copies). With the GPU cut (ctx.gpu_clusters) it only lists the copies and uploads the list; cluster_pass_gpu
    // records the compute.
    void cut_clusters(FrameCtx& ctx, JobSystem* jobs);
    void cut_clusters_gpu(FrameCtx& ctx, std::size_t count);
    // The GPU cut's compute passes (before the passes that draw): cull, scan, arguments, gather.
    // `phase` 0: the whole cut; with occlusion 1: the first pass (set 0), 2: the second (set 1, after the pyramid is
    // built).
    void cluster_pass_gpu(FrameCtx& ctx, u32 phase = 0);
    // Lod3D::occlusion: the depth pyramid from `depth` (a pass's single-sample depth), and the pass that draws the
    // frame's opaque meshes into a depth of their own when no pre-pass does. Both record into the frame; false when
    // the pyramid could not be built (the second pass then tests nothing).
    bool build_depth_pyramid(FrameCtx& ctx, const GpuTexture& depth);
    void occluder_pass(FrameCtx& ctx);
    // Which clustered draws a pass draws: the first pass's and the second's (set 0's camera view and set 1's).
    enum : u32 { cluster_first = 1, cluster_second = 2, cluster_both = 3 };
    // The index buffer clustered meshes draw from this render: the GPU cut's, or the CPU cut's.
    SDL_GPUBuffer* cluster_index_buffer(u32 set = 0) const;
    // Draws `ref`'s copies in view `view` (0 the camera's, 1 + k the cascade k's, 1 the single map) with indirect
    // draws.
    template <typename Uniforms>
    void draw_cluster_indirect(const DrawRef& ref, SDL_GPUCommandBuffer* commands, SDL_GPURenderPass* pass, Uniforms& u,
                               u32 view, u32 set = 0) const;
    // Waits for the GPU and reads the cut's statistics (Lod3D::stats_readback), or, for `picks`, which clusters it
    // chose.
    void read_cluster_stats(FrameCtx& ctx);
    bool read_cluster_picks(IViewBackend3D& view, std::vector<ClusterPick3D>& out) override;
    bool read_cluster_draws(IViewBackend3D& view, std::vector<ClusterDraw3D>& out) override;
    // The GPU cut. `_gc_*` are its compute pipelines and buffers; `_gc` what this render set up (valid while `active`).
    bool _gpu_clusters = false;        // the device can (capabilities)
    bool _occlusion_available = false; // and can build a depth pyramid (RendererCapabilities3D::occlusion_culling)
    bool _occlusion_warned = false;
    bool _occlusion_history_warned = false;
    SDL_GPUComputePipeline* _gc_cull_occ = nullptr;         // cluster_cull_occ.comp
    SDL_GPUComputePipeline* _hiz_depth_pipeline = nullptr;  // hiz_depth.comp
    SDL_GPUComputePipeline* _hiz_reduce_pipeline = nullptr; // hiz_reduce.comp
    std::array<GpuTexture, 4> _hiz_spare;       // 1 x 1, written by no one: bound where a pass has fewer levels to make
    SDL_GPUComputePipeline* _gc_cull = nullptr; // cluster_cull.comp
    SDL_GPUComputePipeline* _gc_scan = nullptr; // cluster_scan.comp
    SDL_GPUComputePipeline* _gc_args = nullptr; // cluster_args.comp
    SDL_GPUComputePipeline* _gc_gather = nullptr; // cluster_gather.comp
    std::shared_ptr<GpuBuffer> _gc_jobs;          // a copy each: slot, scene, bits, scale, first cluster
    // The cut's outputs. Set 0 is the cut's (all views); with Lod3D::occlusion, set 1 holds the second pass's clusters
    // (the camera's view alone) and set 0's camera view the first pass's.
    struct GcBuffers {
        std::shared_ptr<GpuBuffer> scan;    // the counts, then their scan: a row of all clusters a view
        std::shared_ptr<GpuBuffer> blocks;  // the scan's block sums
        std::shared_ptr<GpuBuffer> args;    // indirect draws, a (view, copy) each
        std::shared_ptr<GpuBuffer> list;    // the chosen elements, a queue a mesh
        std::shared_ptr<GpuBuffer> counts;  // statistics, then each queue's length (then, in set 1, the occlusion's)
        std::shared_ptr<GpuBuffer> indices; // the gathered indices
    };
    std::array<GcBuffers, 2> _gcb;
    std::shared_ptr<GpuBuffer> _gc_job_history; // a word a copy: where its clusters start in the view's history
    struct GcDispatch {
        const GpuClusterChunk* chunk = nullptr;
        u32 first_job = 0, jobs = 0;
        u32 threads = 0;       // the clusters of its copies, all
        u32 first_cluster = 0; // its first copy's first cluster among all
        u32 queue = 0;         // where its queue starts in _gc_list
        u32 queue_size = 0;    // and how many (view, cluster)s it has room for
    };
    std::vector<std::shared_ptr<GpuClusterChunk>> _chunks;
    u32 _next_chunk_id = 0;
    // Room in a chunk for a mesh of `indices` indices and `clusters` clusters (a chunk made if none has): the chunk,
    // and where its ranges start.
    std::shared_ptr<GpuClusterChunk> allocate_cluster_range(u32 indices, u32 clusters, u32& index_first,
                                                            u32& table_first);
    std::shared_ptr<GpuMeshBufferPool> _mesh_buffers;
    void collect_mesh_buffers();
    struct GcFrame {
        bool active = false;
        u32 jobs = 0, views = 0, clusters = 0; // copies, passes' views, clusters in all copies
        u32 room = 0;                          // triangles the gathered buffer holds
        u32 table_bytes = 0;
        std::vector<GcDispatch> dispatches;
        std::vector<GcDispatch>
            dispatches_second;  // with occlusion: the same copies' queues for the second pass (one view)
        bool occlusion = false; // both passes are recorded
        u32 room_second = 0;
        std::vector<u32> job_history;
        std::vector<u8> job_data; // the job table, uploaded
        std::vector<u32> bases;   // each copy's first cluster among all
        std::vector<u8> zeros;
        // The cull's uniform block (cluster_cull.comp's Params), but for the range it is dispatched over.
        std::vector<f32> params;
        bool overflow_warned = false;
    } _gc;
    bool _gc_overflow_warned = false;
    std::vector<DrawRef> _refs;
    std::vector<u32> _ref_results; // active level/cascade outputs, separate from draw inputs
    std::vector<CullGroup> _cull_groups;
    std::vector<Piece> _pieces;
    // The pieces match_copies must look at every render (all but those whose copies stay as submitted and have no id),
    // and where its tasks of them start; made when first wanted for a grouping.
    std::vector<Piece> _taa_awake;
    std::vector<u32> _taa_awake_tasks;
    u64 _taa_awake_grouping = 0;
    // The refs' own number: a new one whenever they are made or refreshed from other commands than last render's.
    u64 _refs_serial = 0, _refs_serials = 0;
    std::vector<u32> _piece_results; // only the current LOD/cascade shape; refreshed each render
    u32 _piece_cascades = ~0u;
    struct PackPiece {
        u32 piece;
        bool alpha;
    };
    std::vector<PackPiece> _pack_pieces; // only selected streamed output work
    std::vector<u32> _pack_tasks;
    std::vector<u32> _tasks; // where each task's pieces start
    // The draw layouts (refs, their pieces and result words, the admission's descriptors and the update lists) of the
    // scenes drawn before this one in the frame, kept aside by their identities (cull_and_upload swaps one back in), so
    // that two scenes drawn in turn do not make each other's anew every render. Validated as the current one is.
    struct ParkedLayout {
        std::array<PreparedKey, 2> keys{};
        bool valid = false;
        u32 total = 0, piece_cascades = ~0u;
        std::vector<DrawRef> refs;
        std::vector<u32> ref_results, piece_results, tasks;
        std::vector<Piece> pieces;
        std::vector<PreparedDraw> draws;
        std::vector<Scene3D::InstanceGroup> groups;
        std::vector<PreparedBatch> batches;
        std::array<PreparedKey, 2> update_keys{};
        std::vector<u32> live_updates;
        std::array<std::vector<u32>, 2> direct_updates;
        std::array<bool, 2> update_cull{};
        bool update_valid = false, update_shadows = false;
        std::array<u32, 2> bound_slots{~0u, ~0u};
        std::array<const Vec4f*, 2> bound_spheres{};
        std::vector<u8> local_static;
        bool local_static_valid = false;
        u64 refs_serial = 0;
        u64 used = 0;
    };
    std::array<ParkedLayout, 3> _layouts_parked;
    u64 _layout_use = 0;
    void swap_layout(ParkedLayout& parked);
    std::vector<u8> _visible; // a copy: the bits of camera_bit, sun_bit and cascade_bit(k) (gpu_renderer3d.cpp)
    std::vector<u8>
        _level_of; // a copy: its level of detail (only filled with Scene3D::lod, for the meshes that have levels)
    std::vector<u32> _caster_list; // the cascades' lists, uploaded
    std::vector<u32> _order;       // draws sorted
    struct MainItem {
        u32 ref, first, count, scene;
        f32 depth;
        bool particle, transparent;
        bool materials = false;
        bool streamed_batch = false; // indexed rows in the current instance upload, one shared material
    };
    std::vector<MainItem> _main_order;
    std::vector<MainItem> _main_transparent;  // camera-dependent copies, separate from compiled opaque spans
    std::vector<std::pair<f32, u32>> _sorted; // an alpha draw's copies, furthest first
};

} // namespace kin::gpu
