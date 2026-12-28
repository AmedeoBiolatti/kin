#include "gpu_device.hpp"
#include "gpu_material3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <kin/platform/log.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace kin::gpu {

namespace {

// shadow_mask.frag's and pick_mask.frag's.
struct CutoffUniforms {
    f32 cutoff[4]; // the alpha below which nothing is drawn
    f32 uv[4];     // the maps' scale and offset (Material3D::uv_scale, uv_offset)
};
static_assert(sizeof(CutoffUniforms) == 32);

} // namespace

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
                                                 BakedVariant baked, GpuPipelineKey* warm_key) const {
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
    const GpuPipelineKey key{.vertex = vertex,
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
                             .extra_write = velocity && pass == Pass::Opaque && !custom,
                             .without = unlit == Unlit::Off ? _shader_without : 0};
    if (warm_key) {
        *warm_key = key;
        return nullptr;
    }
    return _owner->_pipelines.get(key);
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

SDL_GPUGraphicsPipeline* GpuRenderer3D::pipeline(const MeshPipelineRequest& request, GpuPipelineKey* warm_key) const {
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
                .extra_write = request.velocity,
                .without = _shader_without});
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
                               .extra_write = true,
                               .without = _shader_without});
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
                           .samples = sample_count(request.samples),
                           .without = _shader_without};
        auto* result = _owner->_pipelines.get(key);
        if (!result && opaque) {
            key.fragment = ordinary;
            result = _owner->_pipelines.get(key);
        }
        return result;
    }
    return pipeline(request.format, request.samples, m.cull, m.pass, m.mask,
                    m.custom ? m.custom->shader.handle() : nullptr, request.velocity, request.skinned, request.fog,
                    request.lights, m.unlit, request.indexed, m.custom ? nullptr : m.surface, false, request.baked,
                    warm_key);
}

GpuRenderer3D::MaterialUniforms GpuRenderer3D::material_uniforms(const Material3D& material, Unlit unlit) {
    return {{unlit != Unlit::Off && material.emission_mode == EmissionMode3D::Independent ? 0.0f : material.emissive,
             material.unlit || material.wireframe ? 1.0f : 0.0f, material.receives_shadow ? 1.0f : 0.0f,
             // (a cut-out's cutoff; negative: opaque, its alpha means nothing; 0: blended by it)
             material.blend == Blend3D::Mask                            ? std::max(material.alpha_cutoff, 1e-6f)
             : material.blend == Blend3D::Opaque && !material.wireframe ? -1.0f
                                                                        : 0.0f},
            {material.metallic, material.roughness, material.normal_scale, material.occlusion_strength},
            {material.normal ? (material.normal.format() == TextureFormat::Bc5RgUnorm ? 2.0f : 1.0f) : 0.0f,
             material.emissive_texture ? 1.0f : 0.0f,
             pass_of(material) == Pass::Opaque ? 1.0f : 0.0f, pass_of(material) == Pass::Additive ? 1.0f : 0.0f},
            {material.emission_color.r, material.emission_color.g, material.emission_color.b,
             material.emission_mode == EmissionMode3D::Independent ? 1.0f : 0.0f},
            {material.uv_scale.x, material.uv_scale.y, material.uv_offset.x, material.uv_offset.y}};
}

SDL_GPUGraphicsPipeline* GpuRenderer3D::velocity_pipeline(SDL_GPUTextureFormat depth, bool cull, bool mask,
                                                          bool skinned, const GpuSurfaceShader3D* surface, bool morph,
                                                          bool indexed, SDL_GPUShader* guide) const {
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
                       .fragment = guide ? guide
                                   : mask && surface && surface->masks()
                                       ? surface->mask(SurfaceVariant3D::PrepassVelocityMask)
                                       : (mask ? _prepass_velocity_mask_shader : _prepass_velocity_shader).handle(),
                       .blend = GpuBlendMode::Replace,
                       .format = hdr_format,
                       .layout = skinned ? GpuVertexLayout::SkinnedMeshVertices : GpuVertexLayout::MeshVertices,
                       .depth_stencil = depth,
                       .depth = GpuDepthTest::TestWrite,
                       .cull = cull ? GpuCull::Back : GpuCull::None,
                       .extra_format = guide ? SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM : SDL_GPU_TEXTUREFORMAT_INVALID,
                       .extra_write = guide != nullptr});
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
        _owner->_pipelines.offer(shader->shader, spirv, /*keep=*/true);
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
                if (lights)
                    _owner->_pipelines.offer(shader->variants[i], spirv[i], /*keep=*/true);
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

SDL_GPUTextureSamplerBinding GpuRenderer3D::texture_binding(const Texture& texture, Wrap3D wrap_u, Wrap3D wrap_v,
                                                            std::optional<TextureSampler3D> sampler) {
    const auto* gpu = gpu_texture(texture);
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

} // namespace kin::gpu
