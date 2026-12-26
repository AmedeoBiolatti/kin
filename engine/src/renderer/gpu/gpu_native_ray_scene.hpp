#pragma once
#include "gpu_device.hpp"
#include "gpu_light_grid3d.hpp"
#include "gpu_portal_rays3d.hpp"

#include <algorithm>
#include <deque>
#include <kin/render3d/debug_stats3d.hpp>
#include <kin/render3d/scene3d.hpp>
#include <memory>
#include <string>

namespace kin::gpu {
class GpuRenderer3D;
struct NativeGpuTimestamp;
// Per-view bounded completion sink, retained independently of the scene cache and in-flight dispatches.
struct NativeProbeQueryLog {
    std::array<NativeGiQuerySample3D, 9> samples{};
    u32 count = 0;
    u64 dropped = 0;
    void publish(const NativeGiQuerySample3D& sample) noexcept {
        if (count < samples.size())
            samples[count++] = sample;
        else
            ++dropped;
    }
    u32 take(std::span<NativeGiQuerySample3D> output) noexcept {
        const auto n = std::min<std::size_t>(count, output.size());
        if (!n)
            return 0;
        std::copy_n(samples.begin(), n, output.begin());
        std::move(samples.begin() + n, samples.begin() + count, samples.begin());
        count -= u32(n);
        return u32(n);
    }
};
struct NativeRaySceneLimits {
    u32 meshes = 64, instances = 1024;
    u64 bytes = 32ull * 1024 * 1024;
    bool blas_fast_build = false;
};
struct NativeRaySceneStats {
    bool blas_fast_build = false;
    u64 blas_builds = 0, tlas_builds = 0, cache_hits = 0;
    u64 native_bytes = 0, peak_native_bytes = 0;
    u64 buffer_allocations = 0, buffer_frees = 0;
    u64 blas_creations = 0, tlas_creations = 0, descriptor_sets = 0, slot_reuses = 0;
    u32 cached_meshes = 0, instances = 0;
    u64 probe_revision = 0; // geometry/material changes detected during adaptive preparation, before submission
    f32 emission_change = 0; // largest relative change to the gathered emission since the previous preparation
    i32 emission_reference = 1; // negative for the untagged blackout, magnitude identifies the material snapshot
    bool emission_groups = false;
    std::array<Vec4f, 2> emission_scale{}; // RGB gains per group, w identifies the unscaled history
};
// Must match the camera that produced the unjittered geometry attachments.
// Distances and normal offset are world units; direction points toward the selected light.
struct NativeRayShadow {
    Camera3D camera;
    Vec3f toward_light{0, 1, 0};
    f32 max_distance = 100, normal_offset = .002f, min_distance = .001f;
};
// Existing KinGiProbes layout (seven vec4s), followed by a bounded gather's inputs.
struct NativeRayProbes {
    std::array<Vec4f, 7> probes{};
    std::array<u32, 4> batch{}; // y: probes this batch, z: rays per probe
    Mat4f rotation;
    Vec4f sun_direction{}, sun_colour{}, ambient{}, ground{};
    Vec4f tuning{100, .002f, .001f, 1}; // max distance, normal offset, minimum t, bounce feedback
    std::array<u32, 4> adaptive{};      // state offset (vec4s), wake epoch, force updates, reserved; zero for legacy
};
static_assert(sizeof(NativeRayProbes) == 288);
// Mirrors reflection.comp.glsl. The inverse projection includes the prepass jitter and crop.
struct NativeRayReflections {
    Mat4f to_world;
    Vec4f unproject_xy, unproject_zw, sizes;
    std::array<u32, 4> batch{};
    Vec4f sun_direction, sun_colour, ambient, ground, tuning;
    Mat4f previous; // previous picture's world-to-clip matrix, valid when pyramid_word is set
    Vec4f fog;      // RGB and distance density along the reflected segment
    u32 portal_count = 0, pyramid_word = 0;
    Vec2i prior_grid{}; // previous picture's actual half-size grid, independent of this render's extent
    Vec4f fill_direction, fill_colour;
    Vec4f environment{}; // intensity, last specular level (zero for hemisphere), world-to-environment X row in XZ
    std::array<Vec4f, 7> probes{};
    std::array<Vec4f, 2> emission_scale{};
    std::array<GridLight, 32> lamps{}; // batch.z entries, including lights outside the camera frustum
    RayPortals portals;
    Vec4f local_probes{}; // xy: probe count and last specular level, z: exact area emitter count
    std::array<f32, max_reflection_probes3d * 24> probe_records{};
};
static_assert(offsetof(NativeRayReflections, probe_records) == 512 + 32 * sizeof(GridLight) + sizeof(RayPortals));
// What a ray scene is made of, read in place: the meshes, materials and copies stay the submitted scene's. Only a
// stand-in (a posed mesh, a surface's baked material) is kept here. Valid while that scene is unchanged.
struct NativeRayDraw {
    const Mesh3D* mesh = nullptr;
    const Material3D* material = nullptr;
    std::span<const MeshInstance3D> rows;
    bool tinted = true, skinned = false, whole_if_cut = false;
};
struct NativeRayDraws {
    std::vector<NativeRayDraw> draws;
    std::deque<Mesh3D> meshes;
    std::deque<Material3D> materials;
    const Scene3D* scene = nullptr; // set when it is all of a scene, whose lights and particles are then checked too
    bool valid = true;              // false: a draw is outside its instances, and preparing it is refused
    void clear();
    void assign(const Scene3D&);
};
// Experimental static opaque caster snapshot. Bound to one fixed-address device on the renderer thread.
// No camera/cluster culling. Changes use fence-retired slots in a fixed native memory arena.
class NativeRayScene {
public:
    NativeRayScene(GpuDevice&, const char* shader_path, NativeRaySceneLimits = {});
    NativeRayScene(GpuDevice&, std::span<const u8> shader, NativeRaySceneLimits = {});
    ~NativeRayScene();
    static bool validate_shadow(Vec2i extent, const NativeRayShadow&, std::string& error);
    NativeRayScene(const NativeRayScene&) = delete;
    bool prepare(const Scene3D&, std::string& error);
    bool matches_reflection_meshes(const NativeRayDraws&) const;
    bool has_reflection_slot() const;
    static bool validate_probe_scene(const Scene3D&, std::string& error);
    bool prepare_probes(const Scene3D&, std::span<const u8> probe_shader, std::string& error, bool counted = false,
                        bool adaptive = false, GpuRenderer3D* renderer = nullptr);
    bool record_reflections(GpuFrame&, const GpuBuffer&, const GpuTexture& depth, const GpuTexture& normals,
                            const GpuTexture* material, const NativeRayDraws&, GpuRenderer3D&, NativeRayReflections,
                            std::span<const SDL_GPUTextureSamplerBinding, 5> lighting, NativeRayArea area,
                            bool reuse_gi, std::string& error, bool near_light = false);
    bool recordable(std::string& error) const;
    bool record(GpuFrame&, const GpuTexture& output, const GpuTexture& depth, const GpuTexture& normals,
                std::string& error, const NativeRayShadow& = {}, const std::shared_ptr<NativeGpuTimestamp>& = {});
    bool record_probes(GpuFrame&, const GpuBuffer& rays, const GpuBuffer& list, const GpuTexture& probes,
                       const GpuTexture& irradiance, const GpuTexture& moments, const NativeRayProbes&,
                       std::string& error, const std::shared_ptr<NativeGpuTimestamp>& = {},
                       const std::shared_ptr<NativeProbeQueryLog>& = {}, u64 source_render = 0);
    void collect_probe_queries(); // nonblocking fence retirement and completed-dispatch collection
    void clear();
    NativeRaySceneStats stats() const;

private:
    bool prepare_materials(const NativeRayDraws&, GpuRenderer3D*, bool reflections, std::string&,
                           bool reuse_gi = false);
    bool prepare_scene(const NativeRayDraws&, std::string& error, bool probes, bool reflections = false);
    struct State;
    std::unique_ptr<State> _state;
};
} // namespace kin::gpu
