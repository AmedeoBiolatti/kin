#pragma once
#include <kin/render3d/debug3d.hpp>
#include <kin/render3d/errors3d.hpp>

// What a 3D view shows, filled each frame (docs/3d_plan.md): a camera,
// lights, and meshes to draw. Plain data, no GPU: Renderer3D::render() draws it.
//
//     kin::Scene3D scene;
//     scene.camera = kin::Camera3D::orbit(target, 30.0f, 40.0f, 8.0f);
//     scene.draw(cube, kin::Mat4f::rotation_y(angle), {.color = red});
//     scene.draw_instanced(rock, rock_instances);
//     r3d.render(view, scene);

#include <array>
#include <kin/core/math3d.hpp>
#include <kin/render3d/baked_lighting_gpu3d.hpp>
#include <kin/render3d/camera3d.hpp>
#include <kin/render3d/environment3d.hpp>
#include <kin/render3d/mesh3d.hpp>
#include <kin/render3d/particles3d.hpp>
#include <kin/render3d/reflection_probes3d.hpp>
#include <kin/render3d/sky3d.hpp>
#include <kin/renderer/color.hpp>
#include <kin/renderer/data_buffer.hpp>
#include <kin/renderer/render_target.hpp>
#include <kin/renderer/texture.hpp>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace kin {

class ColorLut;
class Model3D;
class ModelBatch3D;

// How a material's colour goes over what is behind it.
enum class Blend3D : u8 {
    Opaque,   // replaces it, hides what is further
    Alpha,    // over it by its alpha (drawn after the opaque, furthest first)
    Additive, // adds light: ordered with alpha foregrounds (additive layers commute only with each other)
    // Opaque where the base colour's alpha reaches Material3D::alpha_cutoff,
    // not drawn where it falls short: leaves, fences, grates. Drawn with the
    // opaque, and casts the cut-out shadow.
    Mask,
};

// What a texture does past 0..1 (glTF's sampler wrap modes).
enum class Wrap3D : u8 {
    Clamp,  // the edge texel goes on
    Repeat, // tiles
    Mirror, // tiles, every other copy flipped
};

// Linear RGB emission is independent of the surface, vertex colours and instance tint. BaseRelative keeps the
// original native material behaviour (a share of the base colour, or the emissive texture when present).
enum class EmissionMode3D : u8 { BaseRelative, Independent };

enum class TextureFilter3D : u8 { Nearest, Linear };
enum class MipFilter3D : u8 { None, Nearest, Linear };
struct TextureSampler3D {
    Wrap3D wrap_u = Wrap3D::Repeat, wrap_v = Wrap3D::Repeat;
    TextureFilter3D min = TextureFilter3D::Linear, mag = TextureFilter3D::Linear;
    MipFilter3D mip = MipFilter3D::Linear;
    friend bool operator==(const TextureSampler3D&, const TextureSampler3D&) = default;
};
enum class MaterialMap3D : u8 { BaseColor, MetallicRoughness, Normal, Occlusion, Emissive, Count };

// The legacy texture-level filter, used only when a material map has no explicit sampler.
inline TextureSampler3D legacy_sampler3d(ScaleMode mode, Wrap3D u, Wrap3D v) {
    return {u, v, mode == ScaleMode::Nearest ? TextureFilter3D::Nearest : TextureFilter3D::Linear,
            mode == ScaleMode::Nearest ? TextureFilter3D::Nearest : TextureFilter3D::Linear,
            mode == ScaleMode::Mipmapped ? MipFilter3D::Linear : MipFilter3D::None};
}

// The backend's copy of a material shader (Renderer3D::create_material_shader).
class IMaterialShaderBackend3D {
public:
    virtual ~IMaterialShaderBackend3D() = default;
    virtual bool valid() const { return true; }
};

// A fragment shader of a material's own, made by Renderer3D::create_material_shader
// or compile_material_shader; cheap to copy (copies share it).
class MaterialShader3D {
public:
    MaterialShader3D() = default;
    explicit MaterialShader3D(std::shared_ptr<IMaterialShaderBackend3D> backend) : _backend(std::move(backend)) {}

    bool valid() const { return _backend && _backend->valid(); }
    explicit operator bool() const { return valid(); }
    const std::shared_ptr<IMaterialShaderBackend3D>& backend() const { return _backend; }

    friend bool operator==(const MaterialShader3D& a, const MaterialShader3D& b) { return a._backend == b._backend; }

private:
    std::shared_ptr<IMaterialShaderBackend3D> _backend;
};

// A surface shader's variants (docs/material_graph_plan.md): the function that sets what kin shades, compiled into
// each of kin's own mesh fragment shaders, in this order. The defines each is compiled with, after #version, are
// surface_variant_defines's (and surface_shader_source(surface, variant)'s wrapper). After the eight every surface has:
// the merged draws' four (mesh_material.frag's: without them a surface's draws are not merged with others of the same
// mesh) and the cut-outs' five (shadow_mask.frag ... visibility_mask.frag's, for a surface that defines
// kin_surface_alpha: without them its cut-outs in those passes follow the base map's alpha), all optional.
enum class SurfaceVariant3D : u8 {
    Plain,
    Fog,
    Lights,
    LightsFog,
    Velocity,
    VelocityFog,
    VelocityLights,
    VelocityLightsFog,
    Material,
    MaterialFog,
    MaterialLights,
    MaterialLightsFog,
    ShadowMask,
    PickMask,
    PrepassMask,
    PrepassVelocityMask,
    VisibilityMask,
    // A surface's vertex variants, for one with an offset (World Position Offset: kin_surface_offset), all optional:
    // mesh.vert, mesh_velocity.vert, mesh_indexed.vert, prepass.vert, prepass_indexed.vert, prepass_velocity.vert,
    // shadow.vert and shadow_mask.vert's (kin_surface_vertex.inc.glsl before each). Without them the surface's vertices
    // are not moved.
    VertexMesh,
    VertexMeshVelocity,
    VertexMeshIndexed,
    VertexPrepass,
    VertexPrepassIndexed,
    VertexPrepassVelocity,
    VertexShadow,
    VertexShadowMask,
    // Baked lighting's (Scene3D::baked_lighting), optional: the light variants reading the bake (a lightmapped copy's
    // lightmap, else the probes'): plain, fog, velocity, velocity and fog. Without them the surface's copies are lit as
    // without the bake; a surface that moves its vertices reads the probes, not lightmaps. A cooked material graph has
    // them where it was cooked for baked lighting (MaterialGraphCookOptions3D::baked_lighting).
    Baked,
    BakedFog,
    VelocityBaked,
    VelocityBakedFog,
    Count
};
inline constexpr u32 surface_required_variants3d = 8, surface_mask_variant3d = u32(SurfaceVariant3D::ShadowMask),
                     surface_vertex_variant3d = u32(SurfaceVariant3D::VertexMesh),
                     surface_baked_variant3d = u32(SurfaceVariant3D::Baked);
// Whether a variant is a vertex shader (World Position Offset's).
constexpr bool surface_vertex_variant(u32 variant) {
    return variant >= surface_vertex_variant3d && variant < surface_baked_variant3d;
}
inline constexpr u32 surface_variant_count3d = u32(SurfaceVariant3D::Count);

// The backend's copy of a surface shader (Renderer3D::create_surface_shader).
class ISurfaceShaderBackend3D {
public:
    virtual ~ISurfaceShaderBackend3D() = default;
    virtual bool valid() const { return true; }
};

// What a surface does that kin can't read in its SPIR-V, for the GI scene, which sees a surface material through a
// stand-in: the surface drawn once over its UV square, with a white vertex colour (docs/rendering_3d.md, Global
// illumination). A material graph's are its compiler's (CompiledMaterialGraph3D::traits); a surface of your own has
// these defaults (as kin's stock surface: what its material's fields emit, its colour times the vertex colour) unless
// it is made with others.
// What the GI scene takes in of a surface material (SurfaceTraits3D::gi): a stand-in drawn from the surface (its
// colour and emission over a square); the material without the surface (its colour and emission fields, not its maps,
// as kin's stock material makes them); nothing (it neither shades nor lights the GI: see-through water).
// WorldXZ samples the same stand-in as StandIn, tiled every four world units on XZ instead of using mesh UVs.
enum class SurfaceGi3D : u8 { StandIn, Fields, None, Terrain, WorldXZ };

struct SurfaceTraits3D {
    // It makes its own emission: the GI scene takes in the stand-in's, whatever the material's emission fields say.
    // Off, a surface material glows there only where those fields emit (Material3D::emits_light).
    bool emission = false;
    // Its base colour reads the vertex colour (the mesh's, times the material's colour and the copy's tint; kin's
    // stock surface does), and its alpha: the GI scene multiplies the stand-in's by the copy's. Off, it doesn't.
    bool vertex_color = true;
    bool vertex_alpha = true;
    // What the GI scene takes in of it (SurfaceGi3D): a stand-in; its material's fields alone, for a surface whose look
    // is a picture of the view or changes every frame (kin's planar surfaces: a mirror's, a portal's), which a stand-in
    // would neither hold nor keep up with (each frame's parameters a new one; its maps may be pictures of the view); or
    // none, for one the GI should see through (water: else a dark lid over the pool, and the light round it wrong);
    // or kin's terrain surface's (kin/render3d/terrain3d.hpp): its grid lifted to the height map (the base map) as the
    // surface lifts it, in its material's colour.
    SurfaceGi3D gi = SurfaceGi3D::StandIn;
    // It writes KinSurface::subsurface (a material graph's subsurface output, not a constant 0): its material scatters
    // under the surface (Material3D::subsurface_radius) where it says, even with Material3D::subsurface 0.
    bool subsurface = false;
    // What it casts its shadow by (its cut-out's alpha, its vertices' offset) reads the time: its shadow maps are drawn
    // again every frame the clock moves, whatever Lights3D::cache_shadows says. Off: they are kept while its
    // parameters and maps are the same (kin's terrain; a graph whose alpha and offset have no time in them).
    bool time = true;

    friend bool operator==(const SurfaceTraits3D&, const SurfaceTraits3D&) = default;
};

// What a material's surface is, in place of its maps' (Material3D::surface): a function `void kin_surface(inout
// KinSurface s)` that changes the surface kin's material makes (kin_stock_surface: colour, alpha, normal, metallic,
// roughness, occlusion, emission) before kin lights, fogs and shadows it, in every variant kin draws (the fog's, the
// lights', the global illumination's, the velocity's). Made by Renderer3D::create_surface_shader or
// compile_surface_shader; cheap to copy (copies share it). `traits` (SurfaceTraits3D) are a copy's own:
// SurfaceShader3D{shader.backend(), traits} is the same shader with others.
class SurfaceShader3D {
public:
    SurfaceShader3D() = default;
    explicit SurfaceShader3D(std::shared_ptr<ISurfaceShaderBackend3D> backend, SurfaceTraits3D traits = {})
        : _backend(std::move(backend)), _traits(traits) {}

    bool valid() const { return _backend && _backend->valid(); }
    explicit operator bool() const { return valid(); }
    const std::shared_ptr<ISurfaceShaderBackend3D>& backend() const { return _backend; }
    const SurfaceTraits3D& traits() const { return _traits; }

    friend bool operator==(const SurfaceShader3D& a, const SurfaceShader3D& b) {
        return a._backend == b._backend && a._traits == b._traits;
    }

private:
    std::shared_ptr<ISurfaceShaderBackend3D> _backend;
    SurfaceTraits3D _traits{};
};

inline constexpr u32 max_material_input_textures3d = 4, max_material_input_buffers3d = 8;
class IMaterialInputsBackend3D {
public:
    virtual ~IMaterialInputsBackend3D() = default;
    virtual bool valid() const = 0;
    virtual std::span<const Texture> textures() const = 0;
    virtual std::span<const DataBuffer> buffers() const = 0;
};
// Immutable shader-specific resource bindings. Handles own allocations, while
// their GPU contents remain mutable. Recreate bindings after graph reallocation
// or shader replacement; declare matching graph reads in consuming passes.
class MaterialInputs3D {
public:
    MaterialInputs3D() = default;
    explicit MaterialInputs3D(std::shared_ptr<const IMaterialInputsBackend3D> backend) : _backend(std::move(backend)) {}
    bool valid() const { return _backend && _backend->valid(); }
    explicit operator bool() const { return valid(); }
    std::span<const Texture> textures() const { return _backend ? _backend->textures() : std::span<const Texture>{}; }
    std::span<const DataBuffer> buffers() const {
        return _backend ? _backend->buffers() : std::span<const DataBuffer>{};
    }
    const std::shared_ptr<const IMaterialInputsBackend3D>& backend() const { return _backend; }
    friend bool operator==(const MaterialInputs3D&, const MaterialInputs3D&) = default;

private:
    std::shared_ptr<const IMaterialInputsBackend3D> _backend;
};

// Material3D::shader_params' floats: a custom `shader` reads the first 16 (four vec4s), a `surface` all of them
// (kin_surface_param(0..15): a material graph's parameters).
inline constexpr u32 surface_param_count3d = 64;
// The most layers of a material's graph maps (Material3D::graph_maps).
inline constexpr u32 max_graph_map_layers3d = 16;

struct Material3D {
    Color color = colors::white; // times the mesh's vertex colours and each instance's tint
    // Emission strength. BaseRelative (legacy default): a share of the base colour or emissive map.
    // Independent: emission_color times the map (white when absent). Past white feeds bloom in HDR.
    f32 emissive = 0.0f;
    bool unlit = false;        // its colour as it is, no light or shade
    bool double_sided = false; // its back faces drawn too (else culled)
    Blend3D blend = Blend3D::Opaque;
    // Opaque meshes cast the sun's shadow (Lights3D::shadow_area) unless this
    // is off, and take it unless `receives_shadow` is.
    bool casts_shadow = true;
    bool receives_shadow = true;
    // Whether Scene3D's decals land on it (opaque meshes; true): off, it is drawn after the decals, over them, so a
    // character walking through a scorch mark's box is not painted with it.
    bool receives_decals = true;
    // Only its triangles' edges, a pixel wide, in its colour (no light),
    // drawn just in front of the faces they edge: a model's wireframe drawn
    // over it, or lines (triangles a, b, b) on the ground. Needs line fill
    // (desktop GPUs have it): where its pipeline can't be made, not drawn.
    bool wireframe = false;
    // The base colour's texture (the mesh's UVs), times the colours above;
    // none: white.
    Texture texture{};

    // glTF's metallic-roughness model. `color` is the base colour: a
    // dielectric's diffuse colour (it reflects 4% as a mirror would), a
    // metal's reflection. The defaults are rough plastic, as before.
    f32 metallic = 0.0f;  // 0 dielectric, 1 metal
    f32 roughness = 1.0f; // 0 a mirror, 1 chalk
    // Times the two factors above: roughness in G, metallic in B (linear
    // data, as glTF stores them); none: 1.
    Texture metallic_roughness{};
    // Tangent-space normals (linear data, green up, as glTF stores them),
    // their slope times `normal_scale`; none: the mesh's normals. Uses the mesh tangent frame when present,
    // otherwise derives the frame from the normal map UVs.
    Texture normal{};
    f32 normal_scale = 1.0f;
    // Ambient light let through, in R (linear data), by `occlusion_strength`
    // (1: all the map says, 0: none); none: all.
    Texture occlusion{};
    f32 occlusion_strength = 1.0f;
    // Light of its own, as a colour (sRGB, as the base colour's texture),
    // times `emissive`; none: the base colour's share, as above.
    Texture emissive_texture{};
    // Blend3D::Mask: below this alpha (the base colour's, times the mesh's,
    // the material's and the copy's) a pixel is not drawn.
    f32 alpha_cutoff = 0.5f;
    // Legacy wrap defaults for maps without a texture_samplers override. Imported maps carry their own samplers.
    Wrap3D wrap_u = Wrap3D::Clamp;
    Wrap3D wrap_v = Wrap3D::Clamp;
    // A fragment shader of its own in place of kin's (docs/rendering_3d.md,
    // Custom shaders), which may light itself as kin's does or not. It reads
    // `shader_params`' first 16 floats (four vec4s) and all the material's fields above. The
    // shadow and pick passes treat the material as they would without it.
    MaterialShader3D shader{};
    std::array<f32, surface_param_count3d> shader_params{};
    MaterialInputs3D inputs{}; // optional extra sampled textures/read-only buffers for shader

    LinearRgb emission_color{1, 1, 1}; // linear factor, times the decoded emissive map (white when absent)
    EmissionMode3D emission_mode = EmissionMode3D::BaseRelative;
    // Subsurface scattering (docs/rendering_3d.md, Subsurface scattering): light that enters the material spreads
    // under its surface before it leaves (skin, wax, marble, jade, milk). `subsurface` is the share of its diffuse
    // light that spreads (0 none to 1); `subsurface_radius` how far red, green and blue spread, in world units
    // (Burley's d a channel, his profile's (e^(-r/d) + e^(-r/3d)) / (8 pi d r), as HDRP's scattering distance:
    // subsurface_radius3d's presets; skin's by default). With `subsurface_transmission` the light on
    // its far side also comes through its thick parts (an ear, a finger, a candle), across the thickness the shadow
    // maps see, else `subsurface_thickness` world units (0: only where a shadow map says). kin's stock lit material or
    // a surface shader (whose KinSurface::subsurface and subsurface_thickness say it a pixel: a mask, a thickness map;
    // one whose traits say it writes the share scatters with `subsurface` 0 too), opaque or cut out (not a custom
    // shader), in a view with a float picture (HDR or temporal anti-aliasing): elsewhere drawn without the spread.
    // Native renderer only.
    f32 subsurface = 0.0f;
    LinearRgb subsurface_radius{0.00106f, 0.00040f, 0.00020f};
    bool subsurface_transmission = false;
    f32 subsurface_thickness = 0.0f;
    // Independent of the image. Omitted entries inherit wrap_u/v and the Texture's legacy scale mode.
    std::array<std::optional<TextureSampler3D>, u32(MaterialMap3D::Count)> texture_samplers{};
    // A surface of its own (SurfaceShader3D: docs/rendering_3d.md, Surface shaders): a function that changes what
    // the fields and maps above make before kin shades it, as kin shades its own (lit or `unlit`, fogged, its
    // lights, global illumination and velocity). It reads `shader_params` (kin_surface_param(0..15)) and the maps
    // above. A `shader` takes its place. The shadow, pick and pre-passes still cut a Blend3D::Mask out by the base
    // colour's alpha, not the surface's.
    SurfaceShader3D surface{};
    // A surface's maps past the five above (a material graph's, past its five slots): a 2D array, a map a layer
    // (Renderer3D::create_map_array), read repeated, filtered and mipmapped. None: a white layer.
    Texture graph_maps{};
    // Where every map is read: the mesh's UV times `uv_scale`, plus `uv_offset` (tiling, as Godot's uv1_scale and
    // Unity's tiling and offset). A transform the model's glTF gives (KHR_texture_transform) is in its UVs already.
    Vec2f uv_scale{1.0f, 1.0f};
    Vec2f uv_offset{0.0f, 0.0f};
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    // With native_adaptive_history, keep a separate indirect-light estimate for each switchable
    // group. Leave the tag in place while setting emissive to zero and restoring it.
    enum class EmissionGroup : u8 { None, A, B };
    EmissionGroup native_emission_group = EmissionGroup::None;
#endif
    // Retain glTF's linear factor, including alpha near a mask threshold. The byte colour remains
    // usable for inspection and existing code that replaces it. An explicit asset patch clears the source.
    struct BaseColorSource {
        LinearColor factor{};
        Color encoded = colors::white;
        friend bool operator==(const BaseColorSource&, const BaseColorSource&) = default;
    };
    BaseColorSource base_color_source{};
    void set_base_color(LinearColor factor) {
        color = to_srgb(factor);
        base_color_source = {factor, color};
    }
    LinearColor base_color_linear() const {
        return color == base_color_source.encoded ? base_color_source.factor : to_linear(color);
    }

    bool uv_identity() const { return uv_scale.x == 1 && uv_scale.y == 1 && uv_offset.x == 0 && uv_offset.y == 0; }

    void set_emission(LinearRgb color, f32 strength = 1.0f) {
        emission_color = color;
        emissive = strength;
        emission_mode = EmissionMode3D::Independent;
    }
    bool emits_light() const {
        return emissive > 0 && (emission_mode == EmissionMode3D::BaseRelative || emission_color.r > 0 ||
                                emission_color.g > 0 || emission_color.b > 0);
    }

    friend bool operator==(const Material3D&, const Material3D&) = default;
};

// One copy of a mesh in a draw_instanced() call. A transform that mirrors
// (a negative scale) turns its faces inside out: draw it double-sided.
// How a draw's copies meet the clip plane of the camera that draws them (Camera3D::clip_plane).
enum class DrawClip3D : u8 {
    camera,      // cut by it (the default)
    whole,       // never cut: what is half-way through a portal, at the exit (PlanarViews3D)
    whole_if_cut // never cut, and drawn only by cameras that have a clip plane: the same, at the entry
};

struct MeshInstance3D {
    Mat4f transform{};
    Color tint = colors::white;
    u32 id = 0; // picking ID; independent of an explicit history_id
    // Stable per-copy identity for temporal history. Keep it for the object's lifetime;
    // use a new value on replacement. Zero retains legacy id/order/spatial matching.
    u64 history_id = 0;
    // Its lightmap with Scene3D::baked_lighting: its placement in the bake (BakedLightingData3D::placements) plus one;
    // 0: none (the bake's probes light it). Read only for a mesh with lightmap UVs.
    u32 lightmap = 0;
    // Zero: keeps the copy free of padding (the shadow caches compare copies byte by byte).
    u32 reserved = 0;
};
static_assert(sizeof(MeshInstance3D) == 88, "a MeshInstance3D without padding (see `reserved`)");

// World-space box enclosing the renderer's transformed mesh spheres. Cache it while transforms
// stay unchanged; recompute after edits. These bounds also cover rotated and negative scales.
Bounds3D instance_bounds(const Mesh3D& mesh, std::span<const Mat4f> transforms);
Bounds3D instance_bounds(const Mesh3D& mesh, std::span<const MeshInstance3D> instances);

// How a light takes part in baked lighting (kin/render3d/baked_lighting3d.hpp). Without baked lighting in the scene
// (Scene3D::baked_lighting) every light is drawn as Realtime.
// - Realtime: drawn each frame, left out of the bake (no bounced light from it in the lightmaps or the probes).
// - Mixed: drawn each frame (its direct light and shadows, on everything); its bounced light is baked.
// - Baked: all of its light is baked, direct and bounced; with baked lighting in the scene it is not drawn at all:
//   lightmapped copies have it in their lightmap, others from the baked probes (no shadows of what moves, no
//   highlight).
enum class LightBake3D : u8 { Realtime, Mixed, Baked };

// Light from far away, in one direction: the sun.
struct DirectionalLight3D {
    Vec3f direction{-0.4f, 1.0f, 0.3f}; // toward the light (any length but zero)
    LinearRgb color{1.0f, 1.0f, 1.0f};  // linear; above 1 is brighter
    LightBake3D bake = LightBake3D::Realtime;
};

// Light from a point: a muzzle flash, a lamp. It falls off with the square of
// the distance, as light does, and is faded to nothing at `radius` (smoothly,
// over its outer part) so that few lights reach a pixel.
struct PointLightSource3D {
    Vec3f position{};
    // Linear; the light a white surface facing it shows, at one unit away.
    // Twice as far is a quarter as bright: a flash a few units from the wall
    // takes tens.
    LinearRgb color{1.0f, 1.0f, 1.0f};
    f32 radius = 5.0f;
    // The light's own size (units): nearer than this it is no brighter, as
    // the light spreads over a body that big (a flash, a fireball, a bulb).
    // At least 0.01.
    f32 size = 0.01f;
    // Times its light in the fog's air (Fog3D::volumetric): 0 lights no fog, more a thicker glow.
    f32 volumetric = 1.0f;
    // A shadow (P3b): drawn into a cube of six faces, at most Lights3D::max_shadowed_points a frame, chosen by
    // importance.
    bool shadow_enabled = false;
    u32 shadow_resolution = 0;       // texels; 0 uses Lights3D::local_shadow_resolution
    f32 shadow_bias = 1.0f;          // map texels
    f32 shadow_normal_offset = 1.5f; // map texels
    f32 shadow_near_plane = 0.05f;   // metres
    f32 shadow_distance = 0.0f;      // metres; 0 uses radius
    f32 shadow_softness = 1.0f;      // map texels
    // Names the light across frames, for the choice of which light has a shadow map (hysteresis) and for its place in a
    // cache; 0: its index in Lights3D::points.
    u32 id = 0;
    LightBake3D bake = LightBake3D::Realtime; // see LightBake3D
};

// Light from a point in a cone: a torch, a lamp shade, a car's headlight (P3b). The same photometry as
// PointLightSource3D
// (`color` is what a white surface facing it, in the cone's middle, shows at one unit) and the same radius and size,
// inside a cone: full light up to `inner_angle` from its axis, falling to none at `outer_angle`, by the glTF punctual
// light's curve, t = clamp((cos a - cos outer) / (cos inner - cos outer), 0, 1), light times t * t (so it is exactly
// zero from the outer angle on and exactly full inside the inner one). Angles are half angles, in degrees.
struct SpotLightSource3D {
    Vec3f position{};
    Vec3f direction{0.0f, -1.0f, 0.0f}; // the way it shines (any length but zero)
    LinearRgb color{1.0f, 1.0f, 1.0f};
    f32 radius = 10.0f;
    f32 size = 0.01f;
    f32 inner_angle = 20.0f; // degrees from the axis (at least 0)
    f32 outer_angle = 30.0f; // degrees; below 90, above `inner_angle` (clamped to 0.1 degrees beyond it)
    f32 volumetric = 1.0f;   // times its light in the fog's air (Fog3D::volumetric): 0 lights no fog
    // A perspective shadow map over the cone, at most Lights3D::max_shadowed_spots a frame (the most important ones).
    bool shadow_enabled = false;
    u32 shadow_resolution = 0;                // texels; 0 uses Lights3D::local_shadow_resolution
    f32 shadow_bias = 1.0f;                   // map texels
    f32 shadow_normal_offset = 1.5f;          // map texels
    f32 shadow_near_plane = 0.05f;            // metres
    f32 shadow_distance = 0.0f;               // metres; 0 uses radius
    f32 shadow_softness = 1.0f;               // map texels
    u32 id = 0;                               // as PointLightSource3D::id, over Lights3D::spots
    LightBake3D bake = LightBake3D::Realtime; // see LightBake3D
};

// A second directional light's shadow: the moon's, when the fill light is the moon (P3b). Its own cascade set, drawn
// from the same casters and over the same `Lights3D::shadow_area` as the sun's, so that at night, or at dusk beside the
// sun's, there are shadows from the light that is there.
struct DirectionalShadow3D {
    bool enabled = false;
    // How dark the shadow is: 1 is as the sun's, 0 none (a map is not drawn at 0). TimeOfDay3D::apply fades it with the
    // moon's height and strength, so that a rising moon does not make shadows pop in.
    f32 strength = 1.0f;
    // 1 to 4 (the sun's `Lights3D::shadow_cascades`, for the fill). Two is enough for the moon's soft, far light.
    u32 cascades = 2;
    u32 resolution = 0;  // each cascade's side; 0: Lights3D::shadow_resolution
    f32 distance = 0.0f; // how far from the camera they reach; 0: Lights3D::shadow_distance
};

// Optional light from below, using the same enabled/settings pattern as other features.
struct GroundAmbient3D {
    bool enabled = false;
    LinearRgb color{0.25f, 0.25f, 0.28f};
};

#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
// Experimental stock sun replacement. Unsupported scenes use their ordinary raster shadows.
// Device creation must also request native ray queries. Distances/offsets are world units.
struct RayQueryShadow3D {
    bool enabled = false;
    bool blas_fast_build = false; // experimental build/trace tradeoff; changing it recreates the native pool
    f32 max_distance = 100, normal_offset = .002f, min_distance = .001f;
    u64 max_native_bytes = 32ull * 1024 * 1024;
};
#endif
struct Lights3D {
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    RayQueryShadow3D ray_query_shadow;
#endif
    DirectionalLight3D sun{};
    // A second sun that casts no shadow, to lift the far side (black: none).
    DirectionalLight3D fill{.direction = {0.6f, 0.4f, -0.5f}, .color = {0.0f, 0.0f, 0.0f}};
    LinearRgb ambient{0.25f, 0.25f, 0.28f}; // light from everywhere, linear
    // With it, ambient light comes from the sky above (`ambient`) to the
    // ground below (ground_ambient.color), by which way a face looks; disabled, from all round.
    GroundAmbient3D ground_ambient{};
    // Light from all round, from a picture (Renderer3D::load_environment):
    // surfaces take their diffuse light from it by their normal and reflect
    // it by roughness, in place of `ambient` (which is then not used; sun,
    // fill and point lights go on). `environment_intensity` times its
    // colours; `environment_rotation` turns it about +y, in degrees. None:
    // the hemisphere above.
    Environment3D environment{};
    f32 environment_intensity = 1.0f;
    f32 environment_rotation = 0.0f;
    // With Scene3D::sky enabled (procedural): the environment is made from the sky, in place of `environment` and
    // `ambient`: ambient light and reflections agree with the sky you see and with the time of day (P3a). It is drawn
    // into a small panorama, filtered as any environment is, and made again only when the sun or the sky moved
    // (Sky3D::light_threshold, light_interval; RenderDebugStats3D::sky_env_*). `environment_intensity` scales it;
    // `environment_rotation` does not apply (it is in world space). Off, or with the image sky, as before.
    bool sky_lights_scene = false;
    // Where the sun casts shadows: a box round what casts and receives them
    // (the level, say). Empty: no shadows. Smaller is sharper.
    Bounds3D shadow_area{};
    u32 shadow_resolution = 2048; // the shadow map's side, in texels
    // 1: one map over the whole area. 2 to 4 (more is 4): that many maps, each
    // fitted to a slice of the camera's view, nearer ones sharper, for a
    // level too big for one map to be sharp. Each is `shadow_resolution`
    // square. The area still limits what casts and receives. Without a
    // depth array to render into, one map is used.
    u32 shadow_cascades = 1;
    // With cascades: how far from the camera they reach (units; past it the
    // sun is not shadowed; never beyond the camera's far plane).
    f32 shadow_distance = 100.0f;
    // The shadow map is kept from one render to the next, and not drawn again when it would come out the same: the sun,
    // the area and the resolution, the camera (what casts into view, and the cascades' fit, depend on it), every
    // caster's mesh, material and copies, and the levels of detail all as they were. Exact (the picture is the one
    // drawn again, to the byte), and a scene that moves pays only a comparison that stops at the first difference; it
    // reuses a whole map only when nothing in its reach moved. Native D32F local spot/point maps can also retain
    // stable opaque rigid depth and redraw the live remainder (up to 64 MiB of auxiliary atlas storage).
    // `RenderDebugStats3D::local_shadow_static_*` reports this partial reuse. A cut-out
    // caster's texture that is drawn into or written to (a render target) is never cached. Off unless asked for, like
    // the other opt-ins (a benchmark that renders one scene many times and means to time the shadows leaves it off).
    // `RenderStats3D::shadow_cached` says when it hit.
    bool cache_shadows = false;
    // At most 16 light a frame: those that reach the view, the strongest
    // and nearest first. Cleared with the draws.
    std::vector<PointLightSource3D> points;
    // Spot lights (P3b): at most 16 a frame, chosen as the points are (the cone's bounding sphere reaches the view, the
    // strongest and nearest first). Cleared with the draws.
    std::vector<SpotLightSource3D> spots;
    // Reflection probes (kin/render3d/reflection_probes3d.hpp): glossy surfaces inside a probe's box reflect its
    // picture, parallax-corrected, in place of the environment. At most max_reflection_probes3d a render (those that
    // reach the view, by priority, then the nearest). Cleared with the draws.
    std::vector<ReflectionProbeSource3D> reflection_probes;
    // Shadows of lights that are not the sun (P3b), all opt-in (a light's `shadow.enabled`; `fill_shadow.enabled`) and
    // off, the picture and the cost are what they were. Of the lights that ask, the most important this many a frame
    // have a map (importance: intensity x reach x the share of the view it covers, with a hysteresis in favour of the
    // lights that had one, so the choice does not flip between frames): up to 8 spots, up to 8 point lights (six
    // faces each). Their maps share one array of depth textures of `local_shadow_resolution` (a light may ask for
    // less: its maps are rounded up to a power of two and packed, so sixteen 256-texel faces share a 1024 layer).
    u32 max_shadowed_spots = 4;
    u32 max_shadowed_points = 2;
    u32 local_shadow_resolution = 1024;
    // The fill light's shadow (the moon): its own cascades and cache; see DirectionalShadow3D.
    DirectionalShadow3D fill_shadow{};
    // How dark the sun's shadow is, 1 (as always) to 0 (none: no map is drawn). Below 1 the picture is drawn by the
    // light shaders (the others know no strength). TimeOfDay3D::apply fades it through twilight when it is asked to.
    f32 sun_shadow_strength = 1.0f;
    // Receiver offsets in shadow-map texels. Defaults preserve the legacy sun
    // shadow. Receiver-plane correction accounts for the depth slope at PCF
    // taps and uses geometric normals, allowing smaller offsets on thin parts.
    f32 shadow_bias = 1.0f;
    f32 shadow_normal_offset = 1.5f;
    bool shadow_receiver_plane_bias = false;
    // Full angular diameter of the sun for native shadow filtering, in degrees (0..5).
    // Zero keeps the fixed 3x3 filter. A positive angle widens shadows away from contact.
    f32 sun_shadow_angle = 0.0f;
};

// Ambient occlusion (GTAO) of the scene's own surfaces: how much of the
// ambient or environment light a crease, a corner or the foot of a wall is
// shut off from. Costs a depth and normal pre-pass of the opaque meshes and
// three compute dispatches, so it is off unless asked for; off, the picture
// and the cost are as without the feature. It dims only the ambient light and
// the environment (diffuse, and reflections by a specular occlusion term),
// never the sun, the fill or the point lights, and not the overlay.
struct AmbientOcclusion3D {
    bool enabled = false;
    f32 radius = 0.5f;    // how far from a surface something can still shut light off (units)
    f32 intensity = 1.0f; // the darkening's power: 1 is the plain answer, more is stronger
    // Compute and blur at half the view's size, then reconstruct using the
    // full-size depth and normals (one extra dispatch and an RG8 target).
    // Faster with less fine detail; falls back to linear upscaling when the
    // optional reconstruction shader is unavailable.
    bool half_resolution = false;
};

// The least and most samples a contact shadow's march takes (ContactShadows3D::steps is clamped to them).
constexpr u32 min_contact_steps = 4;
constexpr u32 max_contact_steps = 64;

// Contact shadows: a short march through the depth buffer toward the sun,
// for the small shadows the cascades are too coarse for (a foot, a pole, a
// plate on the ground). Needs the depth pre-pass (shared with ambient
// occlusion when both are on) and one compute dispatch and blur, so it is
// off unless asked for; off, the picture and the cost are as without it. It
// multiplies only the sun's light, after the shadow map's, and not the
// overlay, blended, additive or wireframe meshes.
struct ContactShadows3D {
    bool enabled = false;
    f32 distance = 0.5f; // how far toward the sun a pixel looks for something in the way (units)
    f32 thickness =
        0.1f; // how deep a thing is taken to be: what is further behind the ray than this lets it pass (units)
    f32 intensity = 1.0f; // 1: fully dark where blocked, less: lighter (0..1)
    u32 steps = 20;       // samples along the march (min_contact_steps to max_contact_steps)
};

// Temporal anti-aliasing: each frame is drawn a fraction of a pixel off (a
// jitter), and a compute pass blends it into the picture of the frames before
// (reprojected by how everything moved, and clamped to the colours near it),
// so edges and fine detail settle to what many samples a pixel would give.
// It replaces MSAA while on: the view draws one sample a pixel whatever
// ViewOptions3D::samples asks. Costs a velocity pre-pass (shared with ambient
// occlusion and contact shadows), a history picture and a compute dispatch, so
// it is off unless asked for; off, the picture and the cost are as without it.
//
// The history belongs to the view (made by the first frame that asks, dropped
// by the first that does not), not the scene: the scene is rebuilt each frame.
// A camera cut should call View3D::reset_history(). Moving meshes are matched
// from one frame to the next by draw order or MeshInstance3D::id: see
// docs/rendering_3d.md for how, and what it cannot do.
// Screen-space reflections (docs/rendering_3d.md, "Screen-space reflections"): each pixel's mirror reflection traced
// against the depth pre-pass (half size), its colour read from the previous frame's picture. A glossy surface reflects
// what is on screen where the trace finds it, in place of the reflection probes' or the environment's, fading out
// toward the screen's edges, where the trace misses, and as it roughens (to `max_roughness`); a mirror's or portal's
// picture still wins. The stock lit shaders only; off on WebGL2. The pre-pass runs for it.
struct ScreenSpaceReflections3D {
    bool enabled = false;
    f32 max_roughness = 0.8f; // blurred more as surfaces roughen; none past this (the probes' or the environment's)
    f32 thickness = 0.3f;     // how deep (world units) what the pre-pass sees is taken to be, behind its front
    f32 max_distance = 40.0f; // how far (world units) a ray goes
    u32 steps = 48;           // marching steps a ray (8 to 128), then a refinement
    f32 intensity = 1.0f;
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    // With SSR enabled, prefer native mirror rays. Unsupported views keep SSR.
    bool native_ray_query = false;
    bool native_glossy = false;                 // GGX samples and reflection history with TAA, mirror rays otherwise
    bool native_second_bounce = false;          // continue once at polished hits within the same distance budget
    u64 max_native_bytes = 32ull * 1024 * 1024; // standalone scene only, native GI shares its own arena
#endif
};

struct TemporalAA3D {
    bool enabled = false;
    f32 blend = 0.9f; // how much of the history stays each frame (0 to 0.98): more is smoother, slower to follow
    // The same where the picture holds still (moving under half a pixel a frame), never below blend (and none with a
    // blend of 0). A still pixel reads its history exactly, so it can keep more: detail finer than a pixel (print,
    // a railing's bars), which one frame's samples miss in some of the jitter's places, stays steady instead of
    // shimmering with the jitter's period. Its clip is wider too (by the spread of the colours round it). After a
    // reset (a cut, the first frame) a still pixel takes the mean of the frames the history holds until that weighs
    // as much. At blend or below, still pixels are treated as moving ones.
    // Below native shading resolution, this also caps sample-weighted reconstruction history during motion
    // (when greater than blend); invalid motion and changing transparent coverage still reject it.
    f32 still_blend = 0.96f;
    // A local-contrast boost on the result, 0 (off) to 1, within surfaces: not at a silhouette or a crease (where the
    // depth bends), whose anti-aliased pixels it would push back into steps. Costs one more dispatch.
    f32 sharpness = 0.0f;
    f32 jitter_scale =
        1.0f; // the jitter's reach: 1 is a pixel; 0 turns the jitter off (no anti-aliasing, for looking at the rest)
    u32 jitter_samples = 8; // frames before the jitter sequence repeats (1 to 16)
};

// Motion blur (CameraEffects3D::motion_blur): what moves across the picture while the shutter is open is smeared along
// its motion, the camera's own and each object's, as a film camera shows it. After the temporal resolve, at the view's
// size, in linear light (so a bright light streaks), before bloom and the tonemap; the HUD drawn over the view stays
// sharp. It reads the temporal anti-aliasing's velocity: without Scene3D::taa the view runs TAA's passes for the
// velocity alone (no jitter, no history), drawing with one sample as TAA does (no MSAA). The first frame after
// View3D::reset_history() (a cut) is not blurred. Native renderer only (WebGL2: off, said once).
struct MotionBlur3D {
    bool enabled = false;
    // How long the shutter is open, in degrees of the frame (0 to 360): 180, half of each frame's motion (a film
    // camera's usual); 360 the whole of it; 0 none.
    f32 shutter_angle = 180.0f;
    f32 max_length = 0.05f; // the longest smear, a fraction of the view's height (0 to 0.25)
    u32 samples = 12;       // colour samples a pixel along its smear (4 to 32): fewer is faster, grainier
    // How much of the camera's own motion smears (0 to 1): 0 leaves a turning or moving camera's view of still things
    // sharp and blurs only what moves in the world (the overlay keeps its own motion).
    f32 camera_scale = 1.0f;
    // 0: each frame's motion, as rendered. Else the motion over 1 / target_fps seconds of Scene3D::time, so the smear
    // is the same length at any frame rate (Scene3D::time must move forward between renders; else as 0).
    f32 target_fps = 0.0f;
};

// Material3D::subsurface_radius for common materials, in metres (Burley's d in red, green and blue: Jensen et al.'s
// measured diffuse mean free paths over 3.5, rounded): human skin, marble, candle wax, jade, whole milk, a leaf.
enum class SubsurfacePreset3D : u8 { Skin, Marble, Wax, Jade, Milk, Leaf };
LinearRgb subsurface_radius3d(SubsurfacePreset3D preset);

// Depth of field (CameraEffects3D::depth_of_field): what is nearer or farther than the focus is blurred, as a real
// lens of the camera's field of view blurs it: a disc as wide as the lens' circle of confusion there (bright lights
// become round bokeh), the near blur spreading over what is in focus behind it. A physical lens: the focal length
// follows from Camera3D::fov and `sensor_height` (a full-frame camera's 24 mm; a wide view blurs little, as a wide lens
// does: bring the focus closer, open the aperture or use a longer lens, a narrower fov, for a shallow focus).
// Perspective cameras only. It runs where the view keeps its picture in floating point: an HDR view, or one with
// Scene3D::taa (else off, said once). Without temporal anti-aliasing it turns the depth pre-pass on (as ambient
// occlusion does), whose depth has no overlay: the overlay is then blurred with what is behind it. Native renderer
// only.
struct DepthOfField3D {
    bool enabled = false;
    f32 focus_distance = 10.0f; // world units (metres) from the camera, along its view, that are sharp
    f32 aperture = 2.8f;        // the f-number: lower blurs more (0.7 to 64)
    f32 sensor_height = 24.0f;  // millimetres (1 to 100)
    // The widest blur, as a radius and a fraction of the view's height (0 to 0.05): what is far from the focus stops
    // blurring more there.
    f32 max_blur = 0.02f;
    u32 quality = 1; // 0 (fewer samples), 1 or 2 (more: smoother discs, slower)
    // The aperture's blades: 0 a round opening (round bokeh), else 3 to 12 straight blades (polygonal bokeh, a
    // hexagon with 6), turned `blade_rotation` degrees.
    u32 blades = 0;
    f32 blade_rotation = 0.0f;
    // The focus follows what is at `focus_point` (0 to 1 across and down the view; the middle by default), measured on
    // the GPU each render, eased toward over `focus_time` seconds of Scene3D::time (0: at once); focus_distance is then
    // where it starts (and after View3D::reset_history()).
    bool autofocus = false;
    Vec2f focus_point{0.5f, 0.5f};
    f32 focus_time = 0.25f;
};

// The blur's radius in pixels of a view `view_height` pixels high at `distance` along the view from `camera`, as
// `dof` puts it: negative in front of the focus, positive behind it, 0 at it (and for an orthographic camera). Before
// DepthOfField3D::max_blur, which the renderer then limits it to.
f32 depth_of_field_radius(const DepthOfField3D& dof, const Camera3D& camera, f32 view_height, f32 distance);

// The lens' own marks (CameraEffects3D::lens), in the view's light before its exposure.
struct Lens3D {
    // Darker toward the corners, as a lens' edges gather less light: how much at the corners (0 none to 1 black), how
    // far in it starts (0.01: only the corners, 1: from the middle), and its shape (1 round, as wide as the view is
    // high; 0 following the view's rectangle).
    f32 vignette = 0.0f;
    f32 vignette_smoothness = 0.5f;
    f32 vignette_roundness = 1.0f;
    // Red and blue pulled apart toward the edges, as a lens bends colours differently: the split at the corners, a
    // fraction of the view's height (0 to 0.02); the bloom splits with the picture.
    f32 chromatic_aberration = 0.0f;
};

// The film's own marks (CameraEffects3D::film), on the finished picture.
struct Film3D {
    // Noise in the brightness, strongest in the mid-tones and moving each render, as a film's grain (0 none to 1); its
    // size in pixels (1 to 4).
    f32 grain = 0.0f;
    f32 grain_size = 1.0f;
};

// How the view's light becomes the picture's colours (CameraEffects3D::grade).
enum class ToneCurve3D : u8 {
    Aces,    // the ACES filmic fit (kin's default): contrasty, bright colours go toward white
    Agx,     // AgX (Blender's): softer, keeps bright colours' hue as they go toward white
    Neutral, // Khronos PBR Neutral: base colours as authored up to near white, then a gentle roll-off
};
struct Grade3D {
    ToneCurve3D tone_curve = ToneCurve3D::Aces;
    // White balance: -1 cooler (bluer) to 1 warmer (more orange); -1 greener to 1 more magenta.
    f32 temperature = 0.0f;
    f32 tint = 0.0f;
    f32 contrast = 1.0f;   // round mid-grey, in stops (0 flat to 2)
    f32 saturation = 1.0f; // 0 grey to 2
    // Then a look from a lookup table (ColorLut: a .cube or a LUT image, as Renderer2D::set_color_output's; a scene
    // file names it by SceneEnvironment3D's grade_lut), cross-faded toward `lut_to` by `lut_mix` (day to night),
    // applied at `lut_strength`.
    std::shared_ptr<const ColorLut> lut;
    std::shared_ptr<const ColorLut> lut_to;
    f32 lut_mix = 0.0f;
    f32 lut_strength = 1.0f;
};

// The glow's shape and the lens' flares (CameraEffects3D::glow): ViewOptions3D::bloom's glow made wide, and what the
// bright light it is made of draws on a lens. They need a view made with bloom (its strength and threshold are the
// glow's); with every value at its default the glow is kin's own (two Gaussian rounds at half size), unchanged.
struct Glow3D {
    // A chain of ever smaller copies of the bright light, blurred back up (as Unreal's, Unity's and Godot's bloom): a
    // wide glow falling off softly over many sizes instead of a narrow one. `radius` (0 to 1) is how much each larger
    // size weighs against the one before: more is wider. Energy-conserving: the glow holds the light it was made of.
    bool wide = false;
    f32 radius = 0.7f;
    // A picture of dust and smudges on the lens, stretched over the view, lit where bright light is near (a scene file
    // names it by SceneEnvironment3D's glow_dirt), this strong (0 to 10).
    Texture dirt;
    f32 dirt_intensity = 0.0f;
    // Ghosts: copies of the bright light mirrored through the middle of the view, `ghost_count` (1 to 8) of them
    // `ghost_spacing` (0 to 1) of the way toward it each, this strong (0 to 10); and a halo, a ring of them
    // `halo_width` (0 to 1) of the way out, this strong. With a little colour fringe, as a lens' own reflections.
    f32 ghosts = 0.0f;
    u32 ghost_count = 4;
    f32 ghost_spacing = 0.35f;
    f32 halo = 0.0f;
    f32 halo_width = 0.45f;
    // Anamorphic streaks: bright light drawn out sideways, `streak_length` (0 to 1) of the view's width each way, this
    // strong (0 to 20), in this colour (an anamorphic lens' blue by default).
    f32 streaks = 0.0f;
    f32 streak_length = 0.3f;
    LinearRgb streak_tint{0.5f, 0.7f, 1.0f};

    // Whether any of it changes the glow (else the glow is kin's own).
    bool shapes_glow() const {
        return wide || (dirt && dirt_intensity > 0.0f) || ghosts > 0.0f || halo > 0.0f || streaks > 0.0f;
    }
};

// What the camera adds to the picture (lens and film), after the scene is rendered and before the 2D drawn over the
// view: off by default; off, the picture and its cost are those without it. Planar views (mirrors, portals) and
// reflection captures are rendered without them: they belong to the eye, not to a picture inside the scene.
struct CameraEffects3D {
    DepthOfField3D depth_of_field{};
    MotionBlur3D motion_blur{};
    // Lens, film and grade go into the view's output (no pass of their own), in a view that keeps a float picture (an
    // HDR view or one with Scene3D::taa; else off, said once). With an HDR 2D pipeline (which tonemaps the frame
    // itself) the tone curve, the look and the grain are the 2D pipeline's: the view keeps the rest.
    Lens3D lens{};
    Film3D film{};
    Grade3D grade{};
    Glow3D glow{};

    // Whether any of the lens, film and grade changes the picture (else the view's output is the plain one).
    bool lens_film_or_grade() const {
        return lens.vignette > 0.0f || lens.chromatic_aberration > 0.0f || film.grain > 0.0f ||
               grade.tone_curve != ToneCurve3D::Aces || grade.temperature != 0.0f || grade.tint != 0.0f ||
               grade.contrast != 1.0f || grade.saturation != 1.0f ||
               ((grade.lut || grade.lut_to) && grade.lut_strength > 0.0f);
    }
};

// Levels of detail: each copy of a mesh made with levels (MeshOptions3D::levels)
// is drawn with the simplest level whose error, projected onto the screen at
// the copy's distance from the camera, is under `error_pixels` / `bias`. One
// level a copy a frame, for every pass that draws it (the camera's, the sun's
// shadow, the depth pre-pass, the velocity, picking), so that a shadow matches
// the surface it falls from. Chosen on the CPU in the cull, from the copy's
// bounding sphere (its nearest point to the camera) and its largest scale;
// there is no hysteresis, so a copy at the edge of a threshold can change level
// as the camera moves (the bound is on error, so what changes is small). Meshes
// without levels, alpha-blended ones (drawn furthest first, which levels would
// break up) and the overlay (which has its own setting) are drawn as before.
// Off, the picture, the statistics and the cost are as without the feature.
// Occlusion culling of clustered meshes (Lod3D::occlusion): clusters hidden behind other geometry are not drawn.
struct Occlusion3D {
    bool enabled = false;
    // The two-pass method never culls what shows (a cluster is tested against this frame's own depth), so these only
    // trade a little culling for safety against rounding. `depth_margin` is relative (a cluster must be behind the
    // pyramid by this fraction of its depth to be culled); `pixel_margin` widens the cluster's screen rectangle
    // by this many pixels each side.
    f32 depth_margin = 0.001f;
    u32 pixel_margin = 1;
};

struct Lod3D {
    bool enabled = false;
    // The most a level may be wrong on the screen, in pixels (the sizes of the
    // view the scene is drawn into).
    f32 error_pixels = 1.0f;
    // Quality multiplier: 2 holds the error to half of error_pixels, 0.5 allows twice.
    f32 bias = 1.0f;
    // The most triangles the GPU's gathered index buffer holds, all passes and copies together (12 bytes a triangle of
    // video memory). A draw unable to reserve its complete finest cut uses its full level-zero mesh in all passes,
    // counted in debug_stats().cluster_budget_fallbacks without readback. Conservative: an actual coarser cut may
    // have fit; coverage takes precedence over the detail/performance target. Zero selects full meshes.
    u32 max_cluster_triangles = 4'000'000;
    // Clusters hidden behind others are not drawn (G3d). Needs `enabled` and Scene3D::debug.gpu_culling (else ignored,
    // with a line in the log) and a device with the GPU cut and ambient occlusion's formats
    // (RendererCapabilities3D::occlusion_culling). The picture is the one without it; what changes is the work. Off by
    // default: it adds a first draw of last frame's visible clusters and a depth pyramid, which pay only where much of
    // the scene is hidden.
    Occlusion3D occlusion{};
};

// The GI scene's limits: levels, voxels a window's side and in all; probes a level (GiProbes3D::spacing grows to keep
// within them).
constexpr u32 max_gi_levels = 4;
constexpr u32 max_gi_side = 256;
constexpr u32 max_gi_voxels = 1u << 22;
constexpr u32 max_gi_probes = 1u << 16;

// Global illumination's first strategy (G5b): probes on a grid over the area, every `spacing` voxels, each casting
// `rays` rays through the GI scene and keeping what it sees (DDGI). A surface takes its diffuse light from the eight
// probes round it, those that can see it, in place of the sky's or the environment's: the sky's light where the
// probes see the sky, the light of every surface they see (lit by the sun and the lamps through rays walked toward
// them, and by the probes themselves: the bounces add up over frames), none through walls.
struct GiProbes3D {
    bool enabled = true;
    // Voxels between neighbouring probes (2, 4 or 8; others are taken as the nearest): the light's finest detail is
    // about this. More where a level would have more than max_gi_probes.
    u32 spacing = 4;
    u32 rays = 128; // rays a probe casts at each update (16 to 256)
    // Probes updated each render: those new to their window first, then the others in turn, the levels sharing them
    // 4 : 2 : 1 from the nearest (0: as many as a million rays allow).
    u32 per_render = 2048;
    // Maximum share of the previous result to keep (0 to 0.99). Young probes limit this by age.
    // When the grid takes multiple batches to fill, the first three lighting samples get weights 1, 2, 3
    // before applying history limits. Distance moments use equal weights during startup.
    // After the sun, the sky or a lamp changed, or a door or a wall moved and came to rest, a probe whose light differs
    // by more than its noise starts again: a long history need not be shortened to keep up with them.
    f32 hysteresis = 0.97f;
    f32 intensity = 1.0f; // their light's strength
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    // Experimental triangle-hit gather; unsupported scenes retain voxel gathering.
    bool native_ray_query = false;
    // Opt-in stable 16-ray classification plus conservative GPU convergence/periodic refresh.
    // `rays` remains the lighting budget; classification rays are additional and share the total ray cap.
    bool native_adaptive_updates = false;
    // Shorten irradiance history after a large step in sun colour or intensity. Independent of update skipping.
    bool native_adaptive_history = false;
    // Fixed per-view arena for geometry, hit attributes and acceleration structures.
    u64 max_native_bytes = 32ull * 1024 * 1024;
    // How far (world units, off at 0) short rays look for what the probes are too coarse to see near each receiver: a
    // window's recess, a kerb's foot, folds. Its light replaces the probes' from there, and ambient occlusion on it.
    // About a metre at human scale. Needs temporal anti-aliasing. Lights its hits, and holds its scene, as
    // Scene3D::ssr's rays do (its max_distance and max_native_bytes), which need not be enabled.
    f32 native_near_reach = 0.0f;
#endif
    // Smooth diffuse probe noise across a continuous receiver in the view. Radius in finest probe spacings
    // (0 to 2, off at 0). Larger footprints trade indirect shadow detail for steadier lighting.
    f32 filter_radius = 0.0f;
};

// Global illumination (docs/rendering_3d.md, "Global illumination"; docs/3d_plan.md, G5): light that reaches a surface
// off other surfaces, and the sky's light kept out of where walls hide it. Its layers: the GI scene, the scene in
// voxels, each holding its distance to the nearest surface, and each voxel a surface touches that surface's colour,
// normal and emission (G5a); the lit scene, the light leaving each of those voxels; and `probes`, the first strategy,
// which light the picture (G5b). The GI scene is in `levels` windows of `side` x `height` x `side` voxels round the
// camera, the first's voxels `cell` wide and each next level's twice the last's (G5c); where one window holds the whole
// `area`, it stays over it, and there are no more. It takes in every opaque and cut-out copy that reaches into `area`
// (skinned copies in their pose; a cut-out where its texture is opaque enough), not the overlay, blended, additive,
// wireframe or unlit ones. Only what changes is made again: the blocks of 8 x 8 x 8 voxels a copy that moved, changed
// or came or went leaves or enters, and those a window gains as the camera moves. RenderDebugOptions3D::gi_view shows
// it and Renderer3D::read_gi_scene reads it back. Off by default; off, the picture and the cost are as without it.
// Needs compute (RendererCapabilities3D::global_illumination); else off, with a line in the log the first time it is
// asked for.
// How the GI's emissive surfaces light the scene (GlobalIllumination3D::emitters). Exact: each is an area light, its
// light integrated where the camera sees, shadowed exactly (and, more coarsely, on the GI scene's voxels, for the
// bounces), with its reflections. Probes: they light only through the probes, as everything the probes gather does:
// cheaper, softer, without contact shadows or reflections of them.
enum class GiEmitters3D : u8 { Exact, Probes };

struct GlobalIllumination3D {
    bool enabled = false;
    // The box it takes in (the level). Empty: nothing, and the feature is off.
    Bounds3D area{};
    f32 cell = 0.15f; // the first level's voxel side (units): the finest detail it has
    u32 levels = 3;   // 1 to max_gi_levels
    // A window's voxels along x and z and along y: multiples of 8 from 32 to max_gi_side (others are rounded up),
    // side x height x side at most max_gi_voxels.
    u32 side = 128;
    u32 height = 64;
    // Skinned copies (animated characters) in the GI scene: a pose that keeps changing makes the blocks round it again
    // every few renders. Off, it holds only what does not bend (as Godot's SDFGI holds static geometry only): the
    // characters are lit by it, but neither shade nor light it.
    bool skinned = true;
    GiProbes3D probes{};
    GiEmitters3D emitters = GiEmitters3D::Exact;
    // The emitters as area lights (emitters Exact): shadowed by the copies' triangles (a bounding volume hierarchy made
    // on the CPU when the GI scene's copies change), on the half-size picture gi_resolve lights. Only emitters the GI
    // numbers, without emissive or base-colour maps; at most `max_emitters` triangles or parallelograms (whole GI
    // emitters, in the GI's numbering; those past it stay with the probes); skinned copies neither emit nor shade here
    // (the probes still carry their light). A scene without such emitters costs what it does with Probes. The
    // reflections share one visibility (the diffuse light's) among the emitters. The light on the view fades out with
    // the probes' toward their windows' edges.
    struct AreaLights {
        u32 max_emitters = 64;
        // A GI emitter whose largest piece is less than this across (metres; 0: half the first level's voxel) stays
        // with the probes: a candle's flame, an eye, a firefly, which the voxels hold about as well, and whose
        // shadows would be finer than them, cost an area light's walk on every texel for little.
        f32 min_size = 0.0f;
        // The occluders' triangles: beyond this many (all copies' together), each mesh but the emitters' shades with a
        // coarser shape of its own (simplified to a half, a quarter... of its triangles: the fewest halvings that fit).
        // The cost grows with the triangles between a surface and an emitter.
        u32 max_triangles = 131072;
        // The share of the view's texels found each render: 1 every texel; 2 half (a checkerboard, alternating); 4 a
        // quarter (one of each 2 x 2, in turn). The others are taken from where their surface was in the render before
        // (those whose surface was not seen there are found too). Fewer cost less and lag more where the light or the
        // shadows move: up to interleave - 1 renders on those texels. Needs the temporal anti-aliasing (its normals of
        // the render before); without it every texel is found.
        u32 interleave = 4;
    } area_lights{};
};

// A persistent, fixed-size collection. Cheap copies share its CPU records; Scene3D keeps a
// handle rather than copying the records each frame. Update between renders, never concurrently
// with rendering. Groups' bounds follow the edits exactly (as instance_bounds of the group's copies would give) at a
// cost of the edit's size: a copy strictly inside its group's bounds that moves only widens them, and a group whose
// bounds an edit may have shrunk is measured again once, when groups() is next read. GPU retention is an optional
// bounded cache.
struct InstanceGroup3D {
    u32 first = 0, count = 0;
    Bounds3D world_bounds{};
};
class InstanceBatch3D {
public:
    InstanceBatch3D() = default;
    static Result3D<InstanceBatch3D> create(Mesh3D mesh, std::vector<MeshInstance3D> instances,
                                            std::vector<InstanceGroup3D> groups = {});
    explicit operator bool() const;
    const Mesh3D& mesh() const;
    std::span<const MeshInstance3D> instances() const;
    std::span<const InstanceGroup3D> groups() const;
    u64 identity() const;
    u64 revision() const;
    // Fixed-size storage/group ranges stay put after edits. Only a group
    // gaining/losing valid bounds changes the renderer's piece layout.
    u64 layout_revision() const;
    struct ChangedRange {
        u32 first = 0, count = 0;
    };
    // Union of edits after a reader's revision. Unknown readers (revision 0, or one from the future) get the whole
    // batch; querying never consumes edits belonging to another reader. Exact up to 16 edits behind the reader; further
    // back it is the span of the 16-instance blocks edited since (a game making thousands of edits a frame gets a tight
    // range, not the batch).
    ChangedRange changed_since(u64 revision) const;
    // The same edits as ascending, disjoint ranges (touching ones merged) appended to `out`: a reader that copies what
    // changed can skip the unedited gap between two far edits. Exact up to 16 edits behind; further back, whole
    // 16-instance blocks.
    void changed_ranges_since(u64 revision, std::vector<ChangedRange>& out) const;
    std::weak_ptr<const void> lifetime() const { return _data; }
    // Fixed size: an out-of-range edit returns a failed Status3D with owned diagnostics. Existing scene handles see the
    // edit on their next render.
    Status3D update(u32 first, std::span<const MeshInstance3D> instances);
    const Diagnostics3D& diagnostics() const;

private:
    InstanceBatch3D(Mesh3D mesh, std::vector<MeshInstance3D> instances, std::vector<InstanceGroup3D> groups = {});
    bool update_operation(u32 first, std::span<const MeshInstance3D> instances);
    struct Data;
    void resolve_bounds() const;
    std::shared_ptr<Data> _data;
};

// A decal (Scene3D::draw_decal; docs/rendering_3d.md, Decals): a picture projected onto the opaque surfaces inside a
// box (scorch marks, paint, dirt, footprints, posters), lit with them. The box is the unit cube [-0.5, 0.5]^3 placed by
// `transform`: the picture lies on its X/Z sides (u along +X, v along +Z, the picture's top at -Z) and is projected
// along -Y, from its top face down through its depth. Drawn after the opaque meshes and before the blended ones, in
// order of their `order`, then by picture (one instanced draw for the decals sharing one); reads the pre-pass's depth
// and normals (RendererCapabilities3D::decals; the pre-pass runs whenever
// a scene has decals). Lands on what the pre-pass draws: opaque and cut-out meshes with stock or surface shaders, not
// custom-shader, blended or unlit ones, nor the overlay.
struct Decal3D {
    Mat4f transform{};
    Texture texture;             // colour (sRGB, as mesh textures) and coverage (alpha); white without
    Texture normal;              // optional tangent-space normal map (green up), bending the surface's normal
    Color color = colors::white; // times the texture, alpha too
    f32 roughness = 0.6f, metallic = 0.0f;
    f32 normal_strength = 1.0f; // how much the normal map bends
    f32 emission = 0.0f;        // the decal's colour as light of its own, this strong (glowing paint, embers)
    // Surfaces turned away from the way the decal is projected from fade: fully drawn where the cosine between their
    // normal and the box's +Y is above `normal_fade`, fading to nothing at 0 (0: no fade; never onto a surface facing
    // away).
    f32 normal_fade = 0.3f;
    // The share of the box's half depth over which the decal fades out toward its top and bottom faces (0: hard).
    f32 depth_fade = 0.25f;
    Wrap3D wrap = Wrap3D::Clamp;
    // Drawing order: lower first, so a higher one lies over a lower one where they overlap. Decals of the same order
    // are drawn together by picture (texture, normal map, wrap), in the order each picture first appears, so that the
    // decals sharing a picture are one draw: give overlapping decals of different pictures different orders when one
    // must lie over the other.
    i32 order = 0;
};

// A one-way viewing aperture: in through entry's front, out of exit's front, as portal_view does for a camera.
// GI rays follow this direction; direct sunlight travels the reverse path, from exit into entry's world.
// Both openings must have positive size. The smaller limits the light. At most eight links participate.
// GI requires both ends inside its field; direct solar shadows use lights.shadow_area on both segments.
// PlanarViews3D fills these from enabled Portal3D's, including openings off screen.
struct PortalLink3D {
    PortalPose3D entry, exit;
};

class Scene3D {
public:
    Scene3D() = default;
    Scene3D(Scene3D&&) noexcept = default;
    Scene3D& operator=(Scene3D&&) noexcept = default;
    // First rejected submission/edit, retained until clear(). Rejection leaves
    // existing commands/poses intact. Explicit acknowledgement keeps commands.
    const Diagnostics3D& diagnostics() const { return _errors; }
    void clear_diagnostics() { _errors.clear(); }

    Camera3D camera{};
    Lights3D lights{};
    AmbientOcclusion3D ambient_occlusion{};
    ContactShadows3D contact_shadows{};
    TemporalAA3D taa{};
    ScreenSpaceReflections3D ssr{};
    CameraEffects3D camera_effects{};
    // Seconds, for materials that move with it (a material graph's time; kin_frame_uniforms' frame.time.x). The
    // application sets it (a game's clock, or a fixed value for a still); kin never advances it.
    f32 time = 0.0f;
    // Anisotropic filtering of the materials' mipmapped textures: where a surface is seen at a slant (a street, a
    // floor, a wall along the view), its texture is read with up to this many samples along the slant, from the mip
    // that fits the slant's short side, instead of with one from the mip that fits its long side (which blurs it into
    // the distance). 1 (the default) is off: trilinear, the picture and the cost as without it; 2 to 16, clamped to
    // RendererCapabilities3D::max_anisotropy. Nearest and unmipmapped textures are read as before. Every pass reads a
    // material's textures alike (the cut-outs' in shadows, the pre-pass and picking; particles), so that a cut-out's
    // edge is the same in all of them; the overlay is drawn with the scene's.
    u32 anisotropy = 1;
    // The mip level the materials' mipmapped textures are read from, moved by this many levels (-2 to 2): negative is
    // finer and sharper, positive blurrier. With temporal anti-aliasing, which averages the shimmer of a finer level,
    // a negative one gives back the sharpness its resolve takes from textures without sharpening the picture (whose
    // boost steepens anti-aliased edges back into steps): Godot moves it -0.5 with its TAA. 0 (the default) is the
    // picture as without it. Read as `anisotropy` is, in every pass. Where RendererCapabilities3D::texture_lod_bias.
    f32 texture_lod_bias = 0.0f;
    // Specular anti-aliasing (Tokuyoshi and Kaplanyan's, Godot's "roughness limiter"): where a surface's normal turns
    // within a pixel (a normal map's bevels, a curved edge, small things far away), a highlight can be thinner than the
    // pixel and very bright: some samples hit it and the next miss it, so it glints and crawls as the view moves, and
    // temporal anti-aliasing gathers the glints into bright lines. The roughness is raised there by how much the
    // normal turns across the pixel (this times its change, at most 0.18 of alpha more), spreading the highlight over
    // the pixel. 0 (the default) is off: the picture as without it; Godot's is 0.25. The scene's, for the overlay too.
    f32 specular_aa = 0.0f;
    // The light a rough specular surface reflects more than once among its microfacets, which single scattering
    // leaves out (Fdez-Aguera's fit: a rough white metal returns all of the light, as a furnace test wants), put back.
    // On by default; off, a rough metal is darker (a white one at roughness 0.8 returns some 45% less of the sun's
    // light, kin's test: test_gpu_specular_multiscatter), as engines that leave it out
    // (Unreal's legacy shading without energy conservation, Substrate off) draw it.
    bool specular_multiscatter = true;
    Lod3D lod{};
    GlobalIllumination3D global_illumination{};
    // Baked lighting (kin/render3d/baked_lighting3d.hpp; Renderer3D::create_baked_lighting): with it, lightmapped
    // copies (MeshInstance3D::lightmap, of meshes with lightmap UVs) take their diffuse light from their lightmap, and
    // other copies from its probes where they are, in place of the ambient light, the environment's, the reflection
    // probes' and global illumination's (their reflections stay). Lights whose LightBake3D is Baked are then not drawn.
    // The stock materials, surface shaders and custom shaders made with KIN_BAKED_LIGHT read it (not unlit materials),
    // with the light variants. Empty: none.
    BakedLighting3D baked_lighting{};
    // The bake's probes taken once a copy for copies no larger than this many probe spacings (their bounding radius):
    // at the copy's middle, three reads a pixel in place of the probes' 48 texel fetches. Such a copy's light is the
    // same all over it but for its normal (no change across it, no probe on the far side of a wall weighed out at each
    // pixel); larger copies, lightmapped ones, surface and custom shaders take the probes at every pixel as ever.
    // 0: every pixel.
    f32 baked_probes_per_copy = 1.0f;
    std::vector<PortalLink3D> portals; // this frame's apertures; clear() drops them with the scene's draws
    RenderDebugOptions3D debug{};      // diagnostic overrides; never GPU-read back by default
    // A sky behind the opaque meshes, and fog over them that agrees with it (render3d/sky3d.hpp, P3a). Off by default:
    // off, the picture and the cost are as without the features.
    Sky3D sky{};
    Fog3D fog{};
    // A layer of volumetric clouds over the scene, lit by the sky and the sun (render3d/sky3d.hpp). Off by default.
    Clouds3D clouds{};
    // Rain, snow, dust and mist round the camera (render3d/particles3d.hpp, P3c): a function of `weather.time` and the
    // camera, drawn as particles (fogged, soft, lit by the scene's light as the layers' looks say). Off by default
    // (every layer's intensity 0: nothing is built, uploaded or drawn). The overlay's weather is ignored.
    Weather3D weather{};
    // Copies wholly outside the camera's view are skipped (each tested as the
    // sphere round its mesh's bounds, moved and scaled with it).
    bool cull = true;

    // What is drawn over the scene, in front of everything in it, seen by its
    // own camera and lit by this scene's lights: a first-person gun or hands,
    // which then never sink into a wall. Made on first use; its own overlay
    // is never drawn. `show_overlay` false leaves it out of the renders until it is true again (a mirror's picture of a
    // first-person scene: PlanarViews3D), keeping it.
    Scene3D& overlay();
    const Scene3D* overlay_if_any() const { return show_overlay ? _overlay.get() : nullptr; }
    bool show_overlay = true;

    // `mesh` placed by `transform`. Draws of the same mesh and material one
    // after another are drawn as one (instanced). history_id follows MeshInstance3D:
    // a stable identity independent of picking; zero retains legacy matching.
    Status3D draw(const Mesh3D& mesh, const Mat4f& transform, const Material3D& material = {},
                  Color tint = colors::white, u32 id = 0, u64 history_id = 0);
    // Each part of `model` (model.hpp), placed by `transform`.
    Status3D draw(const Model3D& model, const Mat4f& transform, Color tint = colors::white, u32 id = 0,
                  u64 history_id = 0);
    // Optional per-part materials, indexed as model.parts. Empty uses imported
    // materials; a nonempty span must match the part count (else rejects the submission).
    Status3D draw(const Model3D& model, const Mat4f& transform, Color tint, u32 id,
                  std::span<const Material3D> materials, u64 history_id = 0);
    // `model` with its animated nodes in a pose (Model3D::node_skeleton: a door, a fan, a crane's arm): `node_matrices`
    // are that skeleton's world matrices in the model's space, one a joint (AnimationPlayer3D::joint_matrices, or
    // compute_world_matrices of a pose). A part that hangs from a node is placed by `transform` times
    // Model3D::part_transform, the others as draw(model, transform) places them; the rest pose's matrices draw what
    // that draws (to float rounding). A part whose node has no matrix here, or one that is not finite, is drawn at rest
    // (said once). A model with skins too: draw_skinned with node matrices, below.
    Status3D draw(const Model3D& model, const Mat4f& transform, std::span<const Mat4f> node_matrices,
                  Color tint = colors::white, u32 id = 0, u64 history_id = 0);
    // A skinned mesh (made from MeshData3D with a skin) in a pose: `joint_matrices` are the matrices of
    // compute_joint_matrices (kin/render3d/skeleton3d.hpp), at least Mesh3D::skin_joint_count() of them, copied into
    // the scene (they need not outlive the call; clear() takes them away). `transform` places the posed mesh: the
    // matrices are in the mesh's own space, so it is the model's placing without the glTF node's. Each call is one copy
    // with its own pose; copies of one mesh and material one after another are drawn as one. Drawn in every pass: the
    // main pass, the sun's shadow, the depth pre-pass (ambient occlusion, contact shadows, occlusion culling's
    // occluders), the temporal anti-aliasing's velocity (from last frame's matrices of the same copy, matched as its
    // model matrix is: by history_id, else legacy id/order/spatial matching) and pick. A mesh without a skin is drawn
    // as by draw(); too few matrices return a failed Status3D with owned diagnostics.
    Status3D draw_skinned(const Mesh3D& mesh, std::span<const Mat4f> joint_matrices, const Mat4f& transform,
                          const Material3D& material = {}, Color tint = colors::white, u32 id = 0, u64 history_id = 0);
    // Every part of `model`: its skinned parts in the pose `joint_matrices` (of Model3D::skeletons[0]) placed by
    // `transform` alone, the others (not skinned) by `transform` times their node's placing, as draw(model, ...) does.
    // The pose is copied into the scene once and every skinned part points at that range (BrainStem's 59 parts keep one
    // set of 18 matrices, not 59). `id` is the picking value for every part; a nonzero
    // history_id identifies the model and is subdivided per part for temporal matching.
    // Asset loaders reject models requiring distinct skin palettes (kin-gltf/2).
    // Only skeletons[0] is posed by this overload.
    Status3D draw_skinned(const Model3D& model, std::span<const Mat4f> joint_matrices, const Mat4f& transform,
                          Color tint = colors::white, u32 id = 0, u64 history_id = 0);
    Status3D draw_skinned(const Model3D& model, std::span<const Mat4f> joint_matrices, const Mat4f& transform,
                          Color tint, u32 id, std::span<const Material3D> materials, u64 history_id = 0);
    // Both poses of a model with skins and animated nodes: its skinned parts by `joint_matrices` (of skeletons[0]), the
    // parts that hang from an animated node by `node_matrices` (of skeletons[node_skeleton], as draw(model, transform,
    // node_matrices) takes them). Empty node matrices: the call above. `meshes`, when not empty, are drawn in place of
    // the parts' meshes (indexed as model.parts; an empty Mesh3D keeps the part's): an entity's own copies of the parts
    // with morph targets (Renderer3D::copy_mesh), shaped by weights of its own.
    Status3D draw_skinned(const Model3D& model, std::span<const Mat4f> joint_matrices, const Mat4f& transform,
                          Color tint, u32 id, std::span<const Material3D> materials,
                          std::span<const Mat4f> node_matrices, u64 history_id = 0,
                          std::span<const Mesh3D> meshes = {});
    // Many copies of `mesh`, in one draw.
    Status3D draw_instanced(const Mesh3D& mesh, std::span<const MeshInstance3D> instances,
                            const Material3D& material = {});
    // The same, met by the cameras' clip planes as `clip` says (Draw::clip): one draw only with draws that say the
    // same.
    Status3D draw_instanced(const Mesh3D& mesh, std::span<const MeshInstance3D> instances, const Material3D& material,
                            DrawClip3D clip);
    Status3D draw_instanced(const Mesh3D& mesh, std::span<const Mat4f> transforms, const Material3D& material = {});
    // Retain a handle; batch records need not be copied into instances(). The batch's groups
    // are read at render time, including bounds refreshed by update().
    Status3D draw_instanced(const InstanceBatch3D& batch, const Material3D& material = {});
    // Every part/material of a persistent static-model batch (model.hpp).
    Status3D draw_instanced(const ModelBatch3D& batch);
    // A spatial cell of plain instances. `world_bounds` must enclose every copy's culling sphere
    // (instance_bounds() computes it). Equal mesh/material cells still merge into one GPU draw;
    // their bounds stay separate for camera and shadow culling. Invalid bounds fall back to
    // per-copy culling. Bounds are copied; transforms/tints/IDs are copied as by draw_instanced().
    Status3D draw_instanced_group(const Mesh3D& mesh, std::span<const Mat4f> transforms, const Bounds3D& world_bounds,
                                  const Material3D& material = {});
    Status3D draw_instanced_group(const Mesh3D& mesh, std::span<const MeshInstance3D> instances,
                                  const Bounds3D& world_bounds, const Material3D& material = {});
    // Room for `count` copies of `mesh`, for the caller to fill (from worker
    // threads, say). Valid until the next draw is added.
    Result3D<std::span<MeshInstance3D>> add_instances(const Mesh3D& mesh, std::size_t count,
                                                      const Material3D& material = {});
    // Particles (P3c): a batch of sprites drawn after the scene's blended meshes, depth-tested and not written, in the
    // order of their depth (`look.sort`: the sprites within it back to front too). The sprites are copied (they need
    // not outlive the call); clear() takes them away. The overlay's are not drawn.
    // Optional stable emitter identity for TAA; zero matches submission order.
    Status3D draw_particles(const ParticleLook3D& look, std::span<const ParticleSprite3D> sprites, u64 history_id = 0);
    // The system's live particles with its desc's look.
    Status3D draw_particles(const ParticleSystem3D& system, u64 history_id = 0);
    // Retains a live GPU emitter; an update changes every scene that holds it.
    Status3D draw_particles(const GpuParticleSystem3D& system);
    std::span<const GpuParticleSystem3D> gpu_particle_draws() const { return _gpu_particle_draws; }

    // A decal (Decal3D), drawn by its `order`, then grouped by picture; clear() takes them away. The overlay's are not
    // drawn.
    Status3D draw_decal(const Decal3D& decal);
    std::span<const Decal3D> decals() const { return _decals; }
    void add_point_light(const PointLightSource3D& light) { lights.points.push_back(light); }
    void add_spot_light(const SpotLightSource3D& light) { lights.spots.push_back(light); }
    // Takes the draws, point and spot lights, reflection probes, portals and particles away, the overlay's too
    // (cameras, the sun and the ambient light and the weather stay), keeping their room.
    void clear();
    // The copies of draws()[draw] drawn with `material` from the next render on, their mesh and placing as they are (a
    // mirror's surface drawn as a stand-in in another mirror's picture, then as itself). Failed for a draw out of
    // range.
    Status3D set_draw_material(std::size_t draw, const Material3D& material);
    // Copy `copy` (0 to its count) of draws()[draw] drawn again, at `transform`: its mesh, material, tint and pick id,
    // a skinned copy's pose (the same joint matrices), a batch's copy as a plain one; met by clip planes as `clip` says
    // (a draw of its own unless the one before says the same) and with `history_id` for its temporal history (0: by
    // order). What is half-way through a portal, at the exit too (PlanarViews3D). Failed out of range.
    Status3D draw_again(std::size_t draw, u32 copy, const Mat4f& transform, DrawClip3D clip = DrawClip3D::camera,
                        u64 history_id = 0);

    struct Draw {
        Mesh3D mesh;
        Material3D material;
        u32 first = 0; // into instances()
        u32 count = 0;
        // draw_skinned(): the copies are skinned; copy i's joint matrices start at
        // joint_matrices()[skin_offsets()[skin_first + i]].
        bool skinned = false;
        u32 skin_first = 0;
        u32 group_first = 0, group_count = 0; // into instance_groups(); ungrouped gaps use per-copy culling
        InstanceBatch3D batch{};              // if set, first/count refer to batch.instances(), not instances()
        DrawClip3D clip = DrawClip3D::camera; // draw_instanced(..., clip)
        // set_draw_material calls that changed it since it was added (up to 255): a draw whose material keeps changing
        // (a mirror's, shown and stood in for within one frame) is drawn live, so that the scene's retained records do
        // not change with it.
        u8 material_edits = 0;
        bool material_live() const { return material_edits > 8; }
        // Within draw_identity(), the draw_revision() at submission, extension or material replacement.
        // Poses, edits through exposed instance spans, batch contents and texture updates are independent.
        u64 revision = 0;
    };
    using InstanceGroup = InstanceGroup3D;
    // A batch of particles (draw_particles): its look and sprites [first, first + count) of particle_sprites().
    struct ParticleDraw {
        ParticleLook3D look;
        u32 first = 0;
        u32 count = 0;
        u64 history_id = 0; // stable emitter ID for temporal matching, zero: submission order
    };
    std::span<const ParticleDraw> particle_draws() const { return _particle_draws; }
    std::span<const ParticleSprite3D> particle_sprites() const { return _particle_sprites; }
    std::span<const Draw> draws() const { return _draws; }
    // Mesh3D-command identity/revision, independent of camera, lights and particles.
    // A move gives its destination a fresh identity and invalidates the source revision.
    u64 draw_identity() const { return _draw_stamp.identity; }
    u64 draw_revision() const { return _draw_stamp.revision; }
    // The same, but not for the materials of draws that keep changing theirs (Draw::material_live), while what kind of
    // draw each is (its blend, facing, shadow and shader) stays: what is kept between renders of the other draws.
    u64 draw_layout_revision() const { return _draw_stamp.layout; }
    u64 pose_revision() const { return _draw_stamp.pose; }
    // Weak identity token: becomes zero on destruction or move, even if a reader
    // holds it locked. Prepared submissions never keep a source scene alive.
    std::weak_ptr<const u64> draw_lifetime() const {
        if (!_draw_stamp.lifetime)
            _draw_stamp.lifetime = std::make_shared<u64>(_draw_stamp.identity);
        return _draw_stamp.lifetime;
    }
    std::span<const MeshInstance3D> instances() const { return _instances; }
    // A public add_instances() span may be edited without notification. Renderers
    // must read those records each render; clear() ends this exposure.
    bool instances_exposed() const { return _instances_exposed; }
    // After editing a previously returned add_instances() span, invalidate any
    // prepared submission. Fill new spans before prepare(); ordinary rendering
    // continues to read their current values without this notification.
    void modified_instances() { touch_draws(); }
    std::span<const InstanceGroup> instance_groups() const { return _instance_groups; }
    // Skinned copies: the joint matrices of all of them, and where each copy's start (one for each copy of a skinned
    // draw).
    std::span<const Mat4f> joint_matrices() const { return _joints; }
    // Edit an existing pose between renders without resubmitting mesh commands.
    // `first` is an index in joint_matrices() (skin_offsets() locates a copy's pose).
    // The range must fit; indices belong to this scene's current submissions and
    // must be obtained again after clear(). Shared model parts see the same edit.
    // Fixed-size edits preserve draw_revision(); no extra pose storage is kept.
    Status3D update_joint_matrices(u32 first, std::span<const Mat4f> matrices);
    std::span<const u32> skin_offsets() const { return _skin_offsets; }

private:
    bool draw_operation(const Model3D& model, const Mat4f& transform, std::span<const Mat4f> node_matrices,
                        Color tint = colors::white, u32 id = 0, u64 history_id = 0);
    bool draw_operation(const Model3D& model, const Mat4f& transform, Color tint, u32 id,
                        std::span<const Material3D> materials, u64 history_id = 0);
    bool draw_operation(const Model3D& model, const Mat4f& transform, Color tint = colors::white, u32 id = 0,
                        u64 history_id = 0);
    bool draw_operation(const Mesh3D& mesh, const Mat4f& transform, const Material3D& material = {},
                        Color tint = colors::white, u32 id = 0, u64 history_id = 0);
    bool draw_skinned_operation(const Model3D& model, std::span<const Mat4f> joint_matrices, const Mat4f& transform,
                                Color tint, u32 id, std::span<const Material3D> materials,
                                std::span<const Mat4f> node_matrices, u64 history_id = 0,
                                std::span<const Mesh3D> meshes = {});
    bool draw_skinned_operation(const Model3D& model, std::span<const Mat4f> joint_matrices, const Mat4f& transform,
                                Color tint, u32 id, std::span<const Material3D> materials, u64 history_id = 0);
    bool draw_skinned_operation(const Model3D& model, std::span<const Mat4f> joint_matrices, const Mat4f& transform,
                                Color tint = colors::white, u32 id = 0, u64 history_id = 0);
    bool draw_skinned_operation(const Mesh3D& mesh, std::span<const Mat4f> joint_matrices, const Mat4f& transform,
                                const Material3D& material = {}, Color tint = colors::white, u32 id = 0,
                                u64 history_id = 0);
    bool draw_instanced_operation(const ModelBatch3D& batch);
    bool draw_instanced_operation(const InstanceBatch3D& batch, const Material3D& material = {});
    bool draw_instanced_operation(const Mesh3D& mesh, std::span<const Mat4f> transforms,
                                  const Material3D& material = {});
    bool draw_instanced_operation(const Mesh3D& mesh, std::span<const MeshInstance3D> instances,
                                  const Material3D& material = {});
    bool draw_instanced_group_operation(const Mesh3D& mesh, std::span<const MeshInstance3D> instances,
                                        const Bounds3D& world_bounds, const Material3D& material = {});
    bool draw_instanced_group_operation(const Mesh3D& mesh, std::span<const Mat4f> transforms,
                                        const Bounds3D& world_bounds, const Material3D& material = {});
    bool draw_particles_operation(const ParticleSystem3D& system, u64 history_id = 0);
    bool draw_particles_operation(const ParticleLook3D& look, std::span<const ParticleSprite3D> sprites,
                                  u64 history_id = 0);
    bool update_joint_matrices_operation(u32 first, std::span<const Mat4f> matrices);
    std::span<MeshInstance3D> add_instances_operation(const Mesh3D& mesh, std::size_t count,
                                                      const Material3D& material = {});
    std::span<MeshInstance3D> add_instances(const Mesh3D& mesh, std::size_t count, const Material3D& material,
                                            bool skinned, u32 skin_first, DrawClip3D clip = DrawClip3D::camera);
    // One skinned copy whose matrices start at `first_joint` of _joints (already there).
    void add_skinned_copy(const Mesh3D& mesh, u32 first_joint, const Mat4f& transform, const Material3D& material,
                          Color tint, u32 id, u64 history_id = 0);
    void add_group(u32 first, u32 count, const Bounds3D& world_bounds);

    struct DrawStamp {
        DrawStamp();
        ~DrawStamp() { invalidate(); }
        void invalidate() {
            if (lifetime)
                *lifetime = 0;
            lifetime.reset();
        }
        DrawStamp(DrawStamp&& other) noexcept;
        DrawStamp& operator=(DrawStamp&& other) noexcept;
        u64 identity = 0, revision = 0, pose = 0, layout = 0;
        mutable std::shared_ptr<u64> lifetime;
    } _draw_stamp;
    void touch_draws() {
        ++_draw_stamp.revision;
        ++_draw_stamp.layout;
    }
    std::vector<Draw> _draws;
    std::vector<MeshInstance3D> _instances;
    std::vector<InstanceGroup> _instance_groups;
    std::vector<Mat4f> _joints;
    std::vector<u32> _skin_offsets;
    std::vector<GpuParticleSystem3D> _gpu_particle_draws;
    std::vector<ParticleDraw> _particle_draws;
    std::vector<ParticleSprite3D> _particle_sprites;
    std::vector<Decal3D> _decals;
    bool _instances_exposed = false;
    Diagnostics3D _errors;
    bool fail_submission(std::string_view reason) {
        if (_errors.empty())
            fail3d(_errors, "Scene3D", reason);
        return false;
    }
    std::unique_ptr<Scene3D> _overlay;
};

} // namespace kin
