#pragma once
#include "../runtime/audit_trace.hpp"
#ifdef KIN_ENABLE_RENDER_PROBE
#include "explain3d.hpp"

#include <kin/render3d/renderer3d.hpp>
#include <sstream>

namespace kin::audit {
inline void point(JsonWriter& j, Vec3f p) {
    j.begin_array().value(p.x).value(p.y).value(p.z).end_array();
}

// Bound both geometry export and the amount of work done by the offline checker.
inline void mesh(Trace& trace, const void* handle, const MeshData3D& data) {
    const auto id = trace.meshes[handle] = ++trace.next_mesh;
    const auto count = std::min(data.triangle_count(), 24000 - trace.triangles);
    trace.triangles += count;
    trace.emit("mesh", [&](JsonWriter& j) {
        j.field("id", id).field("total", u64(data.triangle_count())).key("triangles").begin_array();
        for (std::size_t i = 0; i < count * 3; i += 3) {
            j.begin_array();
            for (auto k = i; k < i + 3; ++k)
                point(j, data.vertices[data.indices.empty() ? k : data.indices[k]].position);
            j.end_array();
        }
        j.end_array();
    });
}

inline void view(Trace& trace, View3D& view, const Scene3D& scene, const RenderDebugStats3D& stats,
                 const FeatureNotes3D& notes, Renderer3D& renderer, IRendererBackend3D& backend) {
    const auto size = view.size();
    const Rectf viewport{0, 0, f32(size.x), f32(size.y)};
    const auto& camera = scene.camera;
    const auto number = ++trace.views;
    const auto& options = view.backend()->options();
    trace.emit("view", [&](JsonWriter& j) {
        j.field("view", number).field("width", size.x).field("height", size.y);
        point(j.key("eye"), camera.position);
        point(j.key("forward"), camera.forward());
        j.field("near", camera.z_near)
            .field("triangles", stats.triangles)
            .field("shadows", stats.shadow_casters)
            .field("instances", stats.instances);
        if (!options.auto_exposure.enabled)
            j.field("exposure", options.exposure);
        else if (auto exposure = renderer.exposure(view))
            j.field("exposure", *exposure);
        j.key("lod").begin_array();
        for (auto level : stats.lod_copies_by_level)
            j.value(level);
        j.end_array().key("fallbacks").begin_array();
        for (const auto& note : notes.all())
            j.value(std::string(feature_name3d(note.feature)) + ": " + note.why);
        j.end_array();
    });
    if (number == 1 && !trace.pixel.empty()) {
        f32 u, v;
        char comma;
        std::istringstream input(trace.pixel);
        if (!(input >> u >> comma >> v) || comma != ',' || !(u >= 0 && u < 1 && v >= 0 && v < 1))
            throw std::invalid_argument("invalid audit pixel");
        const auto picked = backend.pick(*view.backend(), {i32(u * viewport.w), i32(v * viewport.h)});
        trace.emit("pick", [&](JsonWriter& j) {
            j.field("available", picked.ok());
            if (picked.ok()) {
                const auto& p = *picked.value;
                j.field("id", p.hit ? p.id : 0).field("depth", dot(p.position - camera.position, camera.forward()));
            }
        });
    }
    u32 index = 0;
    for (const auto& draw : scene.draws()) {
        const auto instances = draw.batch ? draw.batch.instances() : scene.instances();
        const auto& material = draw.material;
        const auto mesh = trace.meshes.find(draw.mesh.backend().get());
        for (const auto& copy : instances.subspan(draw.first, draw.count)) {
            if (++index > 2048) {
                trace.emit("limited", [](JsonWriter& j) { j.field("detail", "2048 copies per view"); });
                return;
            }
            const auto center = copy.transform.apply(draw.mesh.bounds().center());
            const auto projected = camera.project(center, viewport);
            trace.emit("object", [&](JsonWriter& j) {
                j.field("view", number)
                    .field("index", index)
                    .field("id", copy.id)
                    .field("history", copy.history_id)
                    .field("mesh", mesh == trace.meshes.end() ? 0u : mesh->second)
                    .field("alpha", material.blend == Blend3D::Alpha)
                    .field("opaque", material.blend == Blend3D::Opaque)
                    .field("metallic", material.metallic)
                    .field("roughness", material.roughness)
                    .field("depth", dot(center - camera.position, camera.forward()));
                j.key("matrix").begin_array();
                for (auto x : copy.transform.m)
                    j.value(x);
                j.end_array();
                if (projected) {
                    const auto radius = instance_bounds(draw.mesh, std::span{&copy, 1}).size().x * .5f;
                    if (auto edge = camera.project(center + camera.right() * radius, viewport)) {
                        const auto r = std::abs(edge->pos.x - projected->pos.x);
                        rect(j, "rect", Rectf{projected->pos.x - r, projected->pos.y - r, 2 * r, 2 * r});
                    }
                }
            });
        }
    }
}
} // namespace kin::audit
#endif
