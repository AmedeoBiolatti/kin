#include "gpu_device.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_light_maps3d.hpp"
#include "gpu_material3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"
#include "gpu_sphere_cull4.hpp"
#include "gpu_visibility3d.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <kin/core/jobs.hpp>
#include <kin/platform/log.hpp>
#include <limits>
#include <numeric>
#include <optional>
#include <string>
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
    // Room for `size` bytes more, for the caller to fill.
    u8* extend(std::size_t size) {
        const std::size_t at = _bytes.size();
        _bytes.resize(at + size);
        return _bytes.data() + at;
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

// What a cut-out's shadow is a function of besides its mesh, its copies and its base map: the alpha it is cut by.
void cutout_key(CacheBytes& payload, const Material3D& material) {
    payload.value(material.alpha_cutoff);
    payload.value(material.base_color_linear().a);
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

} // namespace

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

void GpuRenderer3D::fit_sun_shadow(FrameCtx& ctx) {
    if (ctx.ray_shadow)
        return; // selected before culling; no raster sun map or caster draws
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
        for (u32 i = 0; i < ctx.portal_sun.count + ctx.portal_sun.chains; ++i) {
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

void GpuRenderer3D::clear_local_gather(LocalGatherCache& cache) {
    _local_gather_bytes -= cache.bytes();
    std::vector<LocalGatherCache::Row>().swap(cache.rows);
    std::vector<u32>().swap(cache.copies);
    std::vector<u64>().swap(cache.sort_keys);
    std::vector<u8>().swap(cache.sort_order);
    std::vector<u16>().swap(cache.sort_counts);
    cache.program = {};
    cache.fog_casters.reset();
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
    if (ctx.public_local || view.moon || view.portal_sun || !view.wanted)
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
        if (at == by ||
            (by < _local_cache.size() && at >= first && by >= first && (at - first) / 2 == (by - first) / 2))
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

SDL_GPUGraphicsPipeline* GpuRenderer3D::shadow_restore_pipeline() {
    return _owner->_pipelines.get(GpuPipelineKey{.vertex = _fullscreen_shader.handle(),
                                                 .fragment = _shadow_restore_shader.handle(),
                                                 .layout = GpuVertexLayout::None,
                                                 .depth_stencil = _shadow_format,
                                                 .depth = GpuDepthTest::Overwrite,
                                                 .depth_only = true});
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

// The local views' casters: each view's copies by sphere against its frustum (a spot's cone and its radius, a cube's
// face, a moon cascade as the sun's are tested), the exact bytes each draw is a function of when the cache is on (a
// view whose bytes are those of the render before is not drawn again), and what the others draw: the union of their
// copies as instances, a list of them for each (view, draw, level), and the posed ones' joint offsets.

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
    // Fog can need the identity of a portal map even when the map is drawn
    // every frame. Only overlapping lamp images need this extra check.
    const bool fog_history =
        ctx.portal_shadow_pass && ctx.fog_volume_wanted && ctx.lu.local[1] > 1 && ctx.scene.fog.volumetric.history > 0;
    const auto track = [&](const LocalView& view) { return ctx.shadow_history || (fog_history && !view.portal_sun); };
    std::array<u8, view_limit> deferred{}, compact{};
    for (u32 v = 0; v < _local_views.size(); ++v) {
        // The gather key proves rigid rows for map reuse. Fog also needs
        // their content hash, including when history starts after admission.
        const auto& view = _local_views[v];
        const bool reusable = hits[v] && !ctx.shadow_history && !ctx.public_local;
        const bool needs_key = cache_on || track(view) || view.gi_sun; // (the GI's sun map is always kept)
        compact[v] = reusable && needs_key && plans[v]->rigid && (!track(view) || plans[v]->fog_casters);
        deferred[v] = reusable && (!needs_key || compact[v]);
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
        bool cacheable = (cache_on || track(view) || view.gi_sun) && (!particles || !particles->unstable);
        if (cacheable) {
            std::vector<u8>& bytes = _local_payload;
            bytes.clear();
            CacheBytes payload{bytes};
            payload.value(view.portal_sun ? _shadow_generation
                          : view.moon     ? generation_moon
                          : view.gi_sun   ? generation_gi
                                          : generation_local);
            if (ctx.portal_shadow_pass) {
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
            const auto header = bytes.size();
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
            const auto append_caster = [&](const Found& f) {
                const DrawRef& ref = _refs[f.ref];
                const Material3D& m = ref.draw->material;
                const auto* texture = m.blend == Blend3D::Mask
                                          ? dynamic_cast<const GpuTextureBackend*>(m.texture.backend().get())
                                          : nullptr;
                if (m.blend == Blend3D::Mask && texture && texture->premultiplied()) {
                    return false; // a render target: drawn into without a trace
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
                    return false;
                }
                if (m.blend == Blend3D::Mask) {
                    cutout_key(payload, m);
                    shadow_sampler_key(payload, m, texture, _anisotropy, _lod_bias);
                    payload.value(texture);
                    payload.value(texture ? texture->version() : u64{0});
                }
                if (m.blend != Blend3D::Mask && !ref.skinned) {
                    u8* out = payload.extend(f.copies.size() * sizeof(Mat4f));
                    for (const u32 i : f.copies) {
                        std::memcpy(out, ref.instances[i].transform.m, sizeof(Mat4f));
                        out += sizeof(Mat4f);
                    }
                } else {
                    for (const u32 i : f.copies) {
                        payload.append(ref.instances[i].transform.m, sizeof(f32) * 16);
                        if (m.blend == Blend3D::Mask)
                            payload.value(ref.instances[i].tint.a);
                        if (ref.skinned) {
                            payload.append(ref.joints + ref.skin_first[i],
                                           ref.mesh->skin_bounds.size() * sizeof(Mat4f));
                        }
                    }
                }
                if (f.clustered) {
                    // The cut is a function of these and the hierarchy (the view's matrix and size are in already): not
                    // made for a map kept.
                    payload.value(ctx.lod[0].pixels);
                    payload.value(ctx.lod[0].force);
                }
                return true;
            };
            // Group rigid rows even on the first streamed frame. The same
            // content must give the same fog history before and after admission.
            const bool fog = fog_history && !view.portal_sun && !ctx.shadow_history;
            const bool split = fog && !compact[v];
            const auto append_group = [&](bool rigid) {
                for (const Found& f : found[v]) {
                    if (split) {
                        const auto& ref = _refs[f.ref];
                        if ((ref.retainable && static_shadow_ref(ref, ctx.scene)) != rigid)
                            continue;
                    }
                    if (!append_caster(f))
                        return false;
                }
                return true;
            };
            if (split)
                cacheable = append_group(true);
            const auto live = bytes.size();
            cacheable = cacheable && append_group(false);
            if (cacheable) {
                const bool same = cache.valid && cache.compact == bool(compact[v]) && cache.payload == bytes;
                const bool save_rigid = split && plans[v] && plans[v]->valid && plans[v]->rigid;
                if (track(view) && (!same || !cache.fingerprinted || save_rigid)) {
                    // Views share map slots, but each view's temporal identity
                    // follows its own content even after another view used it.
                    cache.revision = 1469598103934665603ull;
                    u64 rigid = cache.revision;
                    taa_hash(cache.revision, bytes.data(), fog ? header : bytes.size());
                    if (fog) {
                        if (compact[v])
                            rigid = *plans[v]->fog_casters;
                        else
                            taa_hash(rigid, bytes.data() + header, live - header);
                        if (save_rigid)
                            plans[v]->fog_casters = rigid;
                        taa_hash(cache.revision, rigid);
                        taa_hash(cache.revision, bytes.data() + live, bytes.size() - live);
                    }
                    cache.fingerprinted = true;
                } else if (!same) {
                    ++cache.revision;
                    cache.fingerprinted = false;
                }
                if ((cache_on || view.gi_sun) && same) {
                    view.cached = true;
                    // Portal phases share one image. Keep both selections ready;
                    // the pair may only be reused when neither phase changed.
                    if (!ctx.portal_shadow_pass) {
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
        view.static_cached = view.static_build = view.static_skipped = false;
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
        if (static_atlas && (!ensure_local_static_map() || !shadow_restore_pipeline()))
            for (auto& view : _local_views)
                view.static_cached = view.static_build = false;
    }
    // Which views' saved selections are listed for drawing: not those whose saved depth already holds them.
    std::array<u8, view_limit> listed{};
    for (u32 v = 0; v < _local_views.size(); ++v) {
        _local_views[v].static_skipped = deferred[v] && _local_views[v].static_cached;
        listed[v] = deferred[v] && !_local_views[v].static_skipped;
    }
    // The cuts of the clustered copies, for the maps to be drawn (a map kept has not had them made).
    std::size_t output_copies = 0;
    for (u32 v = 0; v < _local_views.size(); ++v) {
        const LocalView& view = _local_views[v];
        if (!view.drawn) {
            continue;
        }
        if (listed[v])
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
    _local_list.resize(std::max<std::size_t>(output_copies, 1)); // (an empty one cannot be uploaded)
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
        const u32 row_count = static_cast<u32>(found[v].size() + (listed[v] ? plans[v]->rows.size() : 0));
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
        if (listed[v] && sort_plan) {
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
            if (!listed[v])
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
                    const LinearColor m = ref.draw->material.base_color_linear();
                    const Color tint = ref.instances[i].tint;
                    g.color[3] = m.a * static_cast<f32>(tint.a) / 255.0f;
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
    ensure_buffer(_local_lists, list_bytes, min_caster_list_buffer);
    _device->upload_storage_buffer(_local_lists->handle(), 0, list_bytes, _local_list.data(),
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

} // namespace kin::gpu
