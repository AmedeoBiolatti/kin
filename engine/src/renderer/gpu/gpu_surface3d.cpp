#include "gpu_device.hpp"
#include "gpu_frame3d.hpp"
#include "gpu_light_maps3d.hpp"
#include "gpu_lighting3d.hpp"
#include "gpu_pass3d.hpp"
#include "gpu_renderer2d_backend.hpp"
#include "gpu_renderer3d.hpp"

#include <array>
#include <cmath>
#include <cstring>

namespace kin::gpu {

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
    // Supplied sun maps are attached after culling. Select their filter before building draw keys.
    ctx.lights_variant =
        ctx.lights_variant || ctx.baked || (_lights_available && shadow_depth && scene.lights.sun_shadow_angle > 0);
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

} // namespace kin::gpu
