#include "gpu_device.hpp"
#include "gpu_draw3d.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_lighting3d.hpp"
#include "gpu_material3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"
#include "gpu_temporal3d.hpp"
#include "gpu_visibility3d.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <kin/core/jobs.hpp>
#include <kin/platform/log.hpp>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace kin::gpu {

namespace {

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

// P3c. Sorts (depth, index) pairs furthest first, stably (equal depths keep their order): a least-significant-digit
// radix sort on the depth's bits, flipped so that larger floats come first. 24,000 pairs take about 0.2 ms where
// std::sort took 1.5.
void radix_sort_far_first(std::vector<std::pair<f32, u32>>& keys, std::vector<std::pair<f32, u32>>& scratch) {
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

} // namespace

// Whether a scene has a particle batch that asks for soft particles (its own, or an active weather layer's).
bool GpuRenderer3D::scene_has_soft_particles(const Scene3D& scene) {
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

} // namespace kin::gpu
