#include <algorithm>
#include <cmath>
#include <kin/ecs/render3d.hpp>
#include <kin/scene/reflection_probes3d.hpp>
#include <string>
#include <unordered_map>
#include <vector>

namespace kin {

struct ReflectionProbes3D::Data {
    Data(Renderer3D& r, std::filesystem::path c) : renderer(r), content(std::move(c)) {}
    Renderer3D& renderer;
    std::filesystem::path content;
    struct Probe {
        ReflectionCapture3D capture;
        u32 side = 0;
        Vec3f position{};
        Quatf rotation{};
        u32 recapture = 0;
        f32 captured_at = 0.0f;
        bool captured = false;
        bool waiting = false;   // due, left for a later update (max_captures)
        u64 seen = 0;           // the update it was last in
        std::string baked;      // the picture it was loaded from (ReflectionProbe3D::baked), if any
        bool unsettled = false; // captured before the lighting view's GI had settled (captured again once it has)
        u32 next_face = 0;      // a live probe's next face to render (ReflectionProbe3D::faces_per_frame)
    };
    std::unordered_map<u64, Probe> probes;
    u64 updates = 0;
    u32 placed = 0, captured = 0;
    u32 lit_updates = 0; // updates in a row the lighting view's GI has had light
};

ReflectionProbes3D::ReflectionProbes3D(Renderer3D& renderer, std::filesystem::path content)
    : _data(std::make_unique<Data>(renderer, std::move(content))) {}
ReflectionProbes3D::~ReflectionProbes3D() = default;
ReflectionProbes3D::ReflectionProbes3D(ReflectionProbes3D&&) noexcept = default;
ReflectionProbes3D& ReflectionProbes3D::operator=(ReflectionProbes3D&&) noexcept = default;
u32 ReflectionProbes3D::probes() const {
    return _data->placed;
}
u32 ReflectionProbes3D::captures() const {
    return _data->captured;
}

Status3D ReflectionProbes3D::update(EcsWorld& world, Scene3D& scene, const View3D* lighting) {
    Data& d = *_data;
    ++d.updates;
    // How settled the borrowed GI is: probes captured before it was are captured again, once, when it is.
    const bool gi = lighting && scene.global_illumination.enabled;
    d.lit_updates = gi && d.renderer.global_illumination_lit(*lighting) ? d.lit_updates + 1 : 0;
    const bool settled = gi && d.lit_updates >= gi_settle;
    d.placed = d.captured = 0;
    Diagnostics3D errors;
    struct Due {
        u64 id;
        u32 hidden;
        f32 z_near;
        u32 faces = 0x3F;
        bool publish = true;
    };
    std::vector<Due> due;
    world.each([&](flecs::entity entity, const ReflectionProbe3D& c) {
        if (!c.enabled)
            return;
        const auto* render = entity.get<RenderTransform3D>();
        const auto* placed = entity.get<WorldTransform3D>();
        const Mat4f* m = render && render->enabled ? &render->matrix : placed ? &placed->matrix : nullptr;
        if (!m)
            return;
        const Vec3f x{m->m[0], m->m[1], m->m[2]}, y{m->m[4], m->m[5], m->m[6]}, z{m->m[8], m->m[9], m->m[10]};
        const Vec3f scale{length(x), length(y), length(z)};
        if (!(scale.x > 1e-6f && scale.y > 1e-6f && scale.z > 1e-6f) || !std::isfinite(scale.x + scale.y + scale.z))
            return;
        const Vec3f position{m->m[12], m->m[13], m->m[14]};
        const Quatf rotation = Quatf::look_rotation(-(z / scale.z), y / scale.y);
        Data::Probe& p = d.probes[entity.id()];
        p.seen = d.updates;
        const u32 side = std::clamp(c.resolution, 16u, 1024u);
        // Baked: loaded from its picture (once), captured only when asked to (`recapture`).
        if (!c.baked.id.empty() && p.baked != c.baked.id) {
            auto loaded = d.renderer.load_reflection_capture(d.content.empty() ? std::filesystem::path(c.baked.id)
                                                                               : d.content / c.baked.id);
            if (!loaded) {
                errors.insert(errors.end(), loaded.diagnostics.begin(), loaded.diagnostics.end());
                return;
            }
            p.capture = *loaded;
            p.side = side;
            p.baked = c.baked.id;
            p.captured = true;
            p.recapture = c.recapture;
            p.position = position;
            p.rotation = rotation;
        }
        if (c.baked.id.empty() && !p.baked.empty())
            p = Data::Probe{.seen = d.updates}; // (no longer baked: captured from now)
        if (!p.capture || (p.baked.empty() && p.side != side)) {
            auto made = d.renderer.create_reflection_capture(side);
            if (!made) {
                errors.insert(errors.end(), made.diagnostics.begin(), made.diagnostics.end());
                return;
            }
            p.capture = *made;
            p.side = side;
            p.captured = false;
        }
        const f32 turn = rotation.x * p.rotation.x + rotation.y * p.rotation.y + rotation.z * p.rotation.z +
                         rotation.w * p.rotation.w;
        const bool moved = length(position - p.position) > 1e-4f || std::abs(std::abs(turn) - 1.0f) > 1e-6f;
        const bool clock = c.interval > 0.0f && scene.time - p.captured_at >= c.interval;
        const bool live = p.baked.empty() &&
                          (!p.captured || p.waiting || moved || clock || c.every_frame || (p.unsettled && settled));
        if (live || c.recapture != p.recapture || p.waiting) {
            Due job{entity.id(), c.hide_self ? static_cast<u32>(entity.id()) : 0u, std::max(c.z_near, 1e-4f)};
            // A live probe that has a whole picture already, nothing else asking for one: some faces, in turn, its
            // picture published when the round ends.
            const u32 per = std::clamp(c.faces_per_frame, 1u, 6u);
            if (c.every_frame && per < 6 && p.captured && !moved && !clock && c.recapture == p.recapture &&
                !(p.unsettled && settled)) {
                job.faces = 0;
                for (u32 k = 0; k < per; ++k)
                    job.faces |= 1u << ((p.next_face + k) % 6);
                p.next_face = (p.next_face + per) % 6;
                job.publish = p.next_face < per; // (the round wrapped: every face rendered since the last)
            } else
                p.next_face = 0;
            due.push_back(job);
        }
        p.position = position;
        p.rotation = rotation;
        p.recapture = c.recapture;
        const auto scaled = [&](Vec3f v) { return Vec3f{v.x * scale.x, v.y * scale.y, v.z * scale.z}; };
        scene.lights.reflection_probes.push_back({.position = position,
                                                  .rotation = rotation,
                                                  .box_offset = rotation.rotate(scaled(c.box_offset)),
                                                  .extent = scaled(c.extent),
                                                  .blend = c.blend,
                                                  .parallax_extent = scaled(c.parallax_extent),
                                                  .parallax = c.parallax,
                                                  .intensity = c.intensity,
                                                  .diffuse = c.diffuse,
                                                  .priority = c.priority,
                                                  .capture = p.capture});
        ++d.placed;
    });
    // Probes whose entities are gone: their captures go.
    for (auto it = d.probes.begin(); it != d.probes.end();)
        it = it->second.seen == d.updates ? std::next(it) : d.probes.erase(it);
    // The captures, of the scene with every probe placed (so each sees the others, as last captured).
    if (max_captures > 0 && due.size() > max_captures) {
        std::ranges::stable_sort(due, [&](const Due& a, const Due& b) {
            const Data::Probe &x = d.probes[a.id], &y = d.probes[b.id];
            return x.captured != y.captured ? !x.captured : x.captured_at < y.captured_at;
        });
        for (std::size_t i = max_captures; i < due.size(); ++i)
            d.probes[due[i].id].waiting = true;
        due.resize(max_captures);
    }
    for (const Due& c : due) {
        Data::Probe& p = d.probes[c.id];
        p.waiting = false;
        if (!d.renderer.capture_reflection(p.capture, scene, p.position,
                                           {.z_near = c.z_near,
                                            .hidden_id = c.hidden,
                                            .global_illumination = gi ? lighting : nullptr,
                                            .faces = c.faces,
                                            .publish = c.publish})) {
            const auto& why = d.renderer.diagnostics();
            errors.insert(errors.end(), why.begin(), why.end());
            continue;
        }
        p.captured = true;
        p.captured_at = scene.time;
        p.unsettled = gi && !settled;
        ++d.captured;
    }
    return status3d(errors.empty(), std::move(errors));
}

Status3D ReflectionProbes3D::bake(EcsWorld& world, Scene3D& scene, const std::filesystem::path& content,
                                  const std::filesystem::path& folder, const View3D* lighting) {
    Data& d = *_data;
    Diagnostics3D errors;
    // Placed first, so each capture sees the others (as last captured or loaded).
    if (auto placed = update(world, scene, lighting); !placed)
        return placed;
    std::vector<flecs::entity> probes;
    world.each([&](flecs::entity entity, const ReflectionProbe3D& c) {
        if (c.enabled)
            probes.push_back(entity);
    });
    for (flecs::entity entity : probes) {
        auto it = d.probes.find(entity.id());
        if (it == d.probes.end() || !it->second.capture)
            continue;
        Data::Probe& p = it->second;
        const auto* c = entity.get<ReflectionProbe3D>();
        if (!d.renderer.capture_reflection(
                p.capture, scene, p.position,
                {.z_near = std::max(c->z_near, 1e-4f),
                 .hidden_id = c->hide_self ? static_cast<u32>(entity.id()) : 0u,
                 .global_illumination = scene.global_illumination.enabled ? lighting : nullptr})) {
            const auto& why = d.renderer.diagnostics();
            errors.insert(errors.end(), why.begin(), why.end());
            continue;
        }
        // Named after its authored id (the scene file's), else its name, else its id.
        const auto authored = world.entities().authored_id(EcsEntity{entity});
        const std::string name = authored && !authored->empty() ? *authored
                                 : entity.name()                ? std::string(entity.name().c_str())
                                                                : std::to_string(entity.id());
        const std::filesystem::path relative = folder / (name + ".hdr");
        if (!d.renderer.save_reflection_capture(p.capture, content / relative)) {
            const auto& why = d.renderer.diagnostics();
            errors.insert(errors.end(), why.begin(), why.end());
            continue;
        }
        entity.get_mut<ReflectionProbe3D>()->baked.id = relative.generic_string();
        p.baked = relative.generic_string(); // (what it holds is that picture already)
        p.captured = true;
    }
    return status3d(errors.empty(), std::move(errors));
}

} // namespace kin
