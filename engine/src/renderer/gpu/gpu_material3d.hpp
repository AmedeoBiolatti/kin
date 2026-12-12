#pragma once

#include "gpu_frame3d.hpp"
#include "gpu_renderer2d_backend.hpp"

#include <cmath>
#include <cstring>
#include <optional>
#include <type_traits>

namespace kin::gpu {

// Fingerprint the inputs already packed for the GPU. Reject transient history
// while those inputs or their opaque backdrop change; a paused effect retains
// ordinary temporal smoothing. All callers supply initialized scalar data.
inline void taa_hash(u64& key, const void* data, std::size_t size) {
    const auto* bytes = static_cast<const u8*>(data);
    while (size >= sizeof(u64)) {
        u64 word;
        std::memcpy(&word, bytes, sizeof(word));
        key = (key ^ word) * 1099511628211ull;
        bytes += sizeof(word);
        size -= sizeof(word);
    }
    while (size--)
        key = (key ^ *bytes++) * 1099511628211ull;
}
template <class T> void taa_hash(u64& key, const T& value) {
    static_assert(std::is_trivially_copyable_v<T>);
    taa_hash(key, &value, sizeof(value));
}
inline bool taa_texture_hash(u64& key, const ITextureBackend* texture) {
    const auto* backend = dynamic_cast<const GpuTextureBackend*>(texture);
    taa_hash(key, backend);
    if (!backend)
        return false;
    taa_hash(key, backend->version());
    taa_hash(key, backend->scale_mode());
    // A render target can be drawn into without a version bump.
    return backend->premultiplied();
}

// Transparent motion and appearance use the same material partition. Reordering
// anonymous draws with different appearances cannot swap their histories.
inline u32 sampler_identity(const std::optional<TextureSampler3D>& sampler) {
    if (!sampler)
        return 0;
    return 1u + (u32(sampler->wrap_u) | u32(sampler->wrap_v) << 2 | u32(sampler->min) << 4 | u32(sampler->mag) << 5 |
                 u32(sampler->mip) << 6);
}
inline bool taa_material_hash(u64& key, const Material3D& material, const ITextureBackend* texture) {
    taa_hash(key, material.color);
    taa_hash(key, material.emission_color);
    taa_hash(key, material.emission_mode);
    taa_hash(key, material.emissive);
    for (const auto& sampler : material.texture_samplers)
        taa_hash(key, sampler_identity(sampler));
    taa_hash(key, material.blend);
    // The parameters something reads: a surface's, a custom shader's first 16; none of a stock material's (each
    // draw's, each frame).
    if (material.surface.backend())
        taa_hash(key, material.shader_params);
    else if (material.shader.backend())
        taa_hash(key, material.shader_params.data(), sizeof(f32) * 16);
    taa_hash(key, material.wrap_u);
    taa_hash(key, material.wrap_v);
    if (!material.uv_identity()) {
        taa_hash(key, material.uv_scale.x);
        taa_hash(key, material.uv_scale.y);
        taa_hash(key, material.uv_offset.x);
        taa_hash(key, material.uv_offset.y);
    }
    const auto shader = material.shader.backend().get();
    taa_hash(key, shader);
    if (const auto surface = material.surface.backend().get())
        taa_hash(key, surface);
    if (const auto* inputs = dynamic_cast<const GpuMaterialInputs3D*>(material.inputs.backend().get()))
        taa_hash(key, inputs->signature);
    return taa_texture_hash(key, texture);
}

// Whether a material scatters under its surface (Material3D::subsurface): kin's stock lit material or a surface
// shader, opaque or cut out (a custom shader's light is its own; blended surfaces are not in the pre-pass).
inline bool subsurface_material(const Material3D& m) {
    if (m.unlit || m.wireframe || m.shader.backend() || (m.blend != Blend3D::Opaque && m.blend != Blend3D::Mask))
        return false;
    if (!m.surface.backend())
        return m.subsurface > 0.0f;
    // A surface shader's: one made with the fields (GpuSurfaceShader3D::subsurface), with a share or writing its own.
    const auto* surface = dynamic_cast<const GpuSurfaceShader3D*>(m.surface.backend().get());
    return surface && surface->subsurface && (m.subsurface > 0.0f || m.surface.traits().subsurface);
}

// The number of `radius`'s profile in `table` (`count` of them so far), added if new; past 16 the nearest one's.
inline u32 subsurface_profile(std::array<LinearRgb, 16>& table, u32& count, LinearRgb radius) {
    const auto apart = [&](const LinearRgb& a) {
        return std::abs(a.r - radius.r) + std::abs(a.g - radius.g) + std::abs(a.b - radius.b);
    };
    u32 nearest = 0;
    for (u32 i = 0; i < count; ++i) {
        if (apart(table[i]) == 0.0f)
            return i;
        if (apart(table[i]) < apart(table[nearest]))
            nearest = i;
    }
    if (count < table.size()) {
        table[count] = radius;
        return count++;
    }
    return nearest;
}

// A scattering material's fields of its block (kin_material_uniforms.inc.glsl's subsurface, subsurface_radius): its
// share, its profile's number in `table`, its fallback thickness, whether light goes through it; its radius.
inline void subsurface_uniforms(std::array<LinearRgb, 16>& table, u32& count, const Material3D& m, f32* sss,
                                f32* radius) {
    sss[0] = std::clamp(m.subsurface, 0.0f, 1.0f);
    // (Its light's mask is this plus one; negative, the same of a material that receives no decals.)
    const f32 profile = static_cast<f32>(subsurface_profile(table, count, m.subsurface_radius));
    sss[1] = m.receives_decals ? profile : -profile - 2.0f;
    sss[2] = std::max(m.subsurface_thickness, 0.0f);
    sss[3] = m.subsurface_transmission ? 1.0f : 0.0f;
    put_color(radius, m.subsurface_radius, 0.0f);
}

} // namespace kin::gpu
