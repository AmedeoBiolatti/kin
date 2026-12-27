// Mirrors and portals (docs/rendering_3d.md): Camera3D::clip_plane, mirror_view, portal_view and kin's planar
// surfaces. The camera arithmetic runs everywhere; the pictures need a GPU (77: skipped without one).
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <kin/ecs/render3d.hpp>
#include <kin/platform/app.hpp>
#include <kin/render3d/local_lights3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/renderer/backend.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <kin/renderer/shader_compiler.hpp>
#include <kin/scene/planar_views3d.hpp>
#include <string_view>
#include <vector>

using namespace kin;

namespace {

constexpr Vec2i extent{160, 120};
constexpr Rectf rect{0, 0, 160, 120};
constexpr f32 aspect = 160.0f / 120.0f;

constexpr f32 pi_v = 3.14159265358979f;
bool near(f32 a, f32 b, f32 eps = 1e-4f) {
    return std::abs(a - b) <= eps;
}
Vec3f ndc(const Mat4f& m, Vec3f p) {
    return m.apply_projective(p);
}
bool same_spot(Vec3f a, Vec3f b) {
    return near(a.x, b.x, 2e-4f) && near(a.y, b.y, 2e-4f);
}

// --- The camera arithmetic ---

void test_plane_through() {
    const Vec4f p = plane_through({0, 2, 0}, {0, 5, 0});
    assert(near(p.x, 0) && near(p.y, 1) && near(p.z, 0) && near(p.w, -2));
    Camera3D camera;
    assert(!camera.clipped());
    camera.clip_plane = p;
    assert(camera.clipped());
}

void test_mirror_view() {
    const Camera3D eye = Camera3D::look_at({1, 3, 6}, {0, 0, 0});
    const Vec4f floor = plane_through({0, 0, 0}, {0, 1, 0});
    const PlanarView3D mirror = mirror_view(eye, floor, aspect);
    // Below the floor as far as the eye is above, looking up through it, and keeping only what is above it.
    assert(near(mirror.camera.position.x, 1) && near(mirror.camera.position.y, -3) &&
           near(mirror.camera.position.z, 6));
    assert(near(mirror.camera.forward().y, -eye.forward().y) && near(mirror.camera.forward().x, eye.forward().x));
    assert(near(mirror.camera.clip_plane.y, 1) && near(mirror.camera.clip_plane.w, -0.005f));
    // A point of the mirror shows in the reflection's picture where the point it reflects does: Q above the floor, its
    // image Q' below, and P where the eye's line to Q' meets the floor.
    const Vec3f q{0.5f, 1.2f, -1.0f};
    const Vec3f q_image{q.x, -q.y, q.z};
    const Vec3f d = q_image - eye.position;
    const Vec3f p = eye.position + d * (-eye.position.y / d.y);
    assert(near(p.y, 0));
    assert(same_spot(ndc(mirror.projector, p), ndc(mirror.camera.view_projection(aspect), q)));
    // The camera's side is the front, whichever way the plane is given.
    const PlanarView3D flipped = mirror_view(eye, Vec4f{0, -1, 0, 0}, aspect);
    assert(near(flipped.camera.position.y, -3) && near(flipped.camera.clip_plane.y, 1));
    // A camera below a ceiling mirror.
    const Camera3D low = Camera3D::look_at({0, 1, 4}, {0, 2, 0});
    const PlanarView3D ceiling = mirror_view(low, plane_through({0, 3, 0}, {0, 1, 0}), aspect);
    assert(near(ceiling.camera.position.y, 5) && near(ceiling.camera.clip_plane.y, -1) &&
           near(ceiling.camera.clip_plane.w, 3 - 0.005f));
}

void test_portal_view() {
    const Camera3D eye = Camera3D::look_at({0.5f, 1, 5}, {0, 0.8f, 0});
    const PortalPose3D entry{{0, 1, 0}, {}};
    const PortalPose3D exit{{20, 1, -4}, Quatf::axis_angle({0, 1, 0}, 90)};
    // In at the entry's front (+Z), out of the exit's front (its +Z: world +X, turned 90 degrees).
    const Vec3f in_front = portal_point(entry, exit, {0, 1, 1});
    assert(near(in_front.x, 19) && near(in_front.y, 1) && near(in_front.z, -4));
    const Vec3f going = portal_rotation(entry, exit).rotate({0, 0, -1});
    assert(near(going.x, 1) && near(going.y, 0) && near(going.z, 0));
    const PlanarView3D through = portal_view(eye, entry, exit, aspect);
    // Behind the exit, as far as the eye is in front of the entry (its 0.5 to the side turned with the portals),
    // keeping what is in front of the exit.
    assert(near(through.camera.position.x, 15, 1e-3f) && near(through.camera.position.z, -3.5f, 1e-3f));
    assert(near(through.camera.clip_plane.x, 1) && near(through.camera.clip_plane.w, -20 - 0.005f, 1e-4f));
    // The entry's points are read where the eye sees them (the same projection, through the portals)...
    const Vec3f p{0.3f, 1.4f, 0};
    assert(same_spot(ndc(through.projector, p), ndc(eye.view_projection(aspect), p)));
    // ...and the picture there shows what lies beyond the exit along that line.
    const Vec3f at_exit = portal_point(entry, exit, p);
    const Vec3f beyond = through.camera.position + (at_exit - through.camera.position) * 3.0f;
    assert(same_spot(ndc(through.projector, p), ndc(through.camera.view_projection(aspect), beyond)));
}

void test_crossing_and_rays() {
    const PortalPose3D entry{{0, 0, 0}, {}, {2, 2}}, exit{{10, 0, 0}, {}, {2, 2}};
    const auto t = portal_crossing(entry, {0, 0, 1}, {0, 0, -1});
    assert(t && near(*t, 0.5f));
    assert(!portal_crossing(entry, {3, 0, 1}, {3, 0, -1}));         // beside the opening
    assert(!portal_crossing(entry, {0, 0, -1}, {0, 0, 1}));         // from behind
    assert(!portal_crossing(entry, {0, 0, 2}, {0, 0, 1}));          // not through
    assert(portal_crossing({{}, {}, {}}, {50, 9, 1}, {50, 9, -1})); // no size: the whole plane
    const auto through = ray_through_portal({{0.5f, 0, 4}, {0, 0, -1}}, entry, exit);
    assert(through && near(through->distance, 4));
    assert(near(through->ray.origin.x, 9.5f) && near(through->ray.origin.z, 0)); // turned half round
    assert(near(through->ray.direction.z, 1));                                   // out of the exit's front
    assert(!ray_through_portal({{5, 0, 4}, {0, 0, -1}}, entry, exit));
    assert(!ray_through_portal({{0, 0, -4}, {0, 0, 1}}, entry, exit));
    // Straddling: closer to the plane than the radius and the views' clip offset (which cuts that far in front of it).
    const auto image = portal_straddle(entry, exit, {0.2f, 0, 0.3f}, 0.5f);
    assert(image && same_spot(image->apply({0.2f, 0, 0.3f}), portal_point(entry, exit, {0.2f, 0, 0.3f})));
    assert(portal_straddle(entry, exit, {0, 0, 0.503f}, 0.5f));
    assert(!portal_straddle(entry, exit, {0, 0, 0.503f}, 0.5f, 0.0f));
    assert(!portal_straddle(entry, exit, {0, 0, 0.6f}, 0.5f));
    assert(!portal_straddle(entry, exit, {1.2f, 0, 0}, 0.5f)); // beside the opening
    assert(!portal_straddle(entry, exit, {0, 0, 0}, 5.0f));    // the wall round it, the floor: too large to go through
    assert(portal_straddle({{}, {}, {}}, exit, {0, 0, 0}, 5.0f)); // no size: anything
}

void test_chain() {
    // Two portals facing each other: each view further back behind the exit, by the gap between them.
    const PortalPose3D a{{-5, 0, 0}, Quatf::axis_angle({0, 1, 0}, 90)}, b{{5, 0, 0}, Quatf::axis_angle({0, 1, 0}, -90)};
    const Camera3D eye = Camera3D::look_at({-3, 0, 0}, {-5, 0, 0});
    const auto chain = portal_chain(eye, a, b, aspect, 3);
    assert(chain.size() == 3);
    assert(near(chain[0].camera.position.x, 7, 1e-3f) && near(chain[1].camera.position.x, 17, 1e-3f) &&
           near(chain[2].camera.position.x, 27, 1e-3f));
    const PlanarView3D second = portal_view(chain[0].camera, a, b, aspect);
    for (int i = 0; i < 16; ++i)
        assert(near(chain[1].projector.m[i], second.projector.m[i], 1e-4f));
}

void test_on_screen() {
    const Camera3D eye = Camera3D::look_at({0, 0, 5}, {0, 0, 0});
    const auto r = planar_on_screen(eye, aspect, {}, {}, {2, 2});
    assert(r && near(r->x + r->w / 2, 0.5f) && near(r->y + r->h / 2, 0.5f));
    const f32 half = 1.0f / (5.0f * std::tan(pi_v / 6) * aspect); // the quad's half width, in clip space
    assert(near(r->w, half, 1e-4f));
    assert(!planar_on_screen(Camera3D::look_at({0, 0, -5}, {0, 0, 0}), aspect, {}, {}, {2, 2})); // from behind
    assert(!planar_on_screen(eye, aspect, {100, 0, 0}, {}, {2, 2}));                             // out of view
    const auto all = planar_on_screen(Camera3D::look_at({0, 0, 1}, {0, 0, -1}), aspect, {}, {}, {100, 100});
    assert(all && near(all->x, 0) && near(all->y, 0) && near(all->w, 1) && near(all->h, 1));
    // Along a wall, beside the camera: cut where it goes behind, on the left half.
    const auto side = planar_on_screen(Camera3D::look_at({0, 0, 0.5f}, {1, 0, 0.5f}), aspect, {}, {}, {100, 100});
    assert(side && side->x + side->w <= 0.5f + 1e-3f);
}

void test_surface_transform() {
    const PortalPose3D entry{{0, 0, 0}, Quatf::axis_angle({0, 1, 0}, 90), {2, 3}};
    const Mat4f m = portal_surface_transform(entry, 0.4f);
    const Vec3f front = m.apply({0.5f, 0.5f, 0.5f}), back = m.apply({0.5f, 0.5f, -0.5f});
    // Its front face in the opening (the portal faces +X), its back 0.4 behind.
    assert(near(front.x, 0) && near(front.y, 1.5f) && near(std::abs(front.z), 1));
    assert(near(back.x, -0.4f) && near(back.y, 1.5f));
}

// A window of the frame shows what the whole frame shows there: a point at (u, v) of the frame is at
// ((u - x) / w, (v - y) / h) of the window, the window's aspect the frame's times w / h. A mirror's cut is turned left
// to right, and its projector still reads where the mirror's point shows.
void test_window() {
    const Camera3D eye = Camera3D::look_at({1, 2, 6}, {0, 0.5f, 0});
    const Rectf window{0.55f, 0.2f, 0.3f, 0.25f};
    Camera3D cut = eye;
    cut.window = window;
    const f32 cut_aspect = aspect * window.w / window.h;
    assert(near(cut.frame_aspect(cut_aspect), aspect));
    const auto screen = [](const Mat4f& vp, Vec3f p) {
        const Vec3f c = vp.apply_projective(p);
        return Vec2f{0.5f + 0.5f * c.x, 0.5f - 0.5f * c.y};
    };
    for (const Vec3f p : {Vec3f{0.8f, 0.9f, 0}, Vec3f{-0.3f, 0.2f, 1}, Vec3f{0.5f, 1.4f, -2}}) {
        const Vec2f whole = screen(eye.view_projection(aspect), p), part = screen(cut.view_projection(cut_aspect), p);
        assert(near(part.x, (whole.x - window.x) / window.w, 1e-3f) &&
               near(part.y, (whole.y - window.y) / window.h, 1e-3f));
    }
    // A mirror's picture cut to where the mirror shows: its projector maps a point of the mirror into the window as the
    // uncut projector maps it into the frame, turned left to right.
    const PlanarView3D whole = mirror_view(eye, plane_through({0, 0, 0}, {0, 1, 0}), aspect);
    PlanarView3D part = whole;
    crop_planar_view(part, window, cut_aspect, true);
    const Vec3f on_mirror{0.4f, 0, 1.5f};
    const Vec2f a = screen(whole.projector, on_mirror), b = screen(part.projector, on_mirror);
    assert(near(b.x, (a.x - (1 - window.x - window.w)) / window.w, 1e-3f) &&
           near(b.y, (a.y - window.y) / window.h, 1e-3f));
    // In the uncut picture, the mirror's point is where the eye sees it, turned left to right.
    const Vec2f seen = screen(eye.view_projection(aspect), on_mirror);
    assert(near(a.x, 1 - seen.x, 1e-3f) && near(a.y, seen.y, 1e-3f));
}

void test_params() {
    Mat4f m;
    for (int i = 0; i < 16; ++i)
        m.m[i] = f32(i + 1);
    Material3D material;
    planar_view_params(material.shader_params, m, 0.1f, 0.75f);
    for (int i = 0; i < 16; ++i)
        assert(material.shader_params[i] == f32(i + 1));
    assert(material.shader_params[16] == 0.1f && material.shader_params[17] == 0.75f);
    assert(material.shader_params[18] == 1.0f && material.shader_params[19] == 1.0f); // the whole picture
    std::array<f32, 8> short_params{};
    planar_view_params(short_params, m); // too short: left alone
    assert(short_params[0] == 0);
    // A picture filling part of its texture (View3D::set_render_size): the projector reads that part, from the top-left
    // (kin_planar_uv's u = 0.5 + 0.5 x / w, v = 0.5 - 0.5 y / w), and the share is in the parameters for the reads.
    const Mat4f identity;
    planar_view_params(material.shader_params, identity, 0.0f, 1.0f, {0.5f, 0.25f});
    Mat4f part;
    std::copy_n(material.shader_params.begin(), 16, part.m);
    const auto uv = [&](f32 x, f32 y) {
        const Vec4f c = part * Vec4f{x, y, 0, 1};
        return Vec2f{0.5f + 0.5f * c.x / c.w, 0.5f - 0.5f * c.y / c.w};
    };
    assert(near(uv(-1, 1).x, 0) && near(uv(-1, 1).y, 0));        // the picture's top-left: the texture's
    assert(near(uv(1, -1).x, 0.5f) && near(uv(1, -1).y, 0.25f)); // its bottom-right: the share's
    assert(material.shader_params[18] == 0.5f && material.shader_params[19] == 0.25f);
}

// --- The pictures ---

struct Rgb {
    int r, g, b;
};

struct Gpu {
    Renderer2D& r;
    Renderer3D& r3d;
    View3D main = r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
    View3D other = r3d.create_view(extent, {.samples = 1, .background = Color::rgb(20, 40, 230)}).value_or({});
    Mesh3D box = r3d.create_mesh(meshes::box({1, 1, 1})).value_or({});
    Mesh3D floor = r3d.create_mesh(meshes::plane({20, 20})).value_or({});
    Mesh3D quad = r3d.create_mesh(meshes::plane({2, 2})).value_or({});
    std::vector<u8> pixels;

    // Renders `first` into the other view (when given), then `scene` into the main view, and reads the main view.
    void frame(const Scene3D& scene, const Scene3D* first = nullptr) {
        r.clear(colors::black);
        if (first) {
            assert(r3d.render(other, *first));
        }
        assert(r3d.render(main, scene));
        r.draw_texture(main.texture(), rect);
        Vec2i size;
        assert(r.read_rgba(rect, pixels, size) && size == extent);
        r.present();
    }
    // Give each probe or fog comparison fresh history and read only its final frame.
    void accumulate(const Scene3D& scene, int frames, bool hdr = false) {
        auto view = r3d.create_view(extent, {.samples = 1, .background = colors::black, .hdr = hdr}).value_or({});
        assert(view);
        accumulate(view, scene, frames);
    }
    void accumulate(View3D& view, const Scene3D& scene, int frames) {
        for (int frame = 0; frame < frames; ++frame) {
            r.clear(colors::black);
            assert(r3d.render(view, scene));
            if (frame + 1 == frames) {
                r.draw_texture(view.texture(), rect);
                Vec2i size;
                assert(r.read_rgba(rect, pixels, size) && size == extent);
            }
            r.present();
        }
    }
    Rgb at(Vec2f p) const {
        const int x = std::clamp(int(p.x), 0, extent.x - 1), y = std::clamp(int(p.y), 0, extent.y - 1);
        const u8* c = &pixels[std::size_t(y * extent.x + x) * 4];
        return {c[0], c[1], c[2]};
    }
    Rgb at(const Camera3D& camera, Vec3f world) const {
        const auto p = camera.project(world, rect);
        assert(p);
        return at(p->pos);
    }
    void capture(std::string_view name) const {
        if (const char* folder = std::getenv("KIN_PLANAR_CAPTURE_DIR")) {
            std::filesystem::create_directories(folder);
            std::ofstream file(std::filesystem::path(folder) / (std::string(name) + ".ppm"), std::ios::binary);
            file << "P6\n" << extent.x << ' ' << extent.y << "\n255\n";
            for (std::size_t i = 0; i < pixels.size(); i += 4)
                file.write(reinterpret_cast<const char*>(pixels.data() + i), 3);
        }
    }
};

Material3D unlit(Color c) {
    return {.color = c, .unlit = true};
}
Mat4f at(Vec3f p) {
    return Mat4f::translation(p);
}

// Two boxes, one each side of x = 0; a clip plane facing -X keeps the left one.
void test_clip_plane(Gpu& g) {
    Scene3D scene;
    scene.camera = Camera3D::look_at({0, 0, 8}, {0, 0, 0});
    assert(scene.draw(g.box, at({-2, 0, 0}), unlit(Color::rgb(230, 20, 20))));
    assert(scene.draw(g.box, at({2, 0, 0}), unlit(Color::rgb(20, 230, 20))));
    g.frame(scene);
    Rgb left = g.at(scene.camera, {-2, 0, 0.5f}), right = g.at(scene.camera, {2, 0, 0.5f});
    assert(left.r > 200 && right.g > 200);
    assert(g.r3d.stats().instances == 2 && g.r3d.stats().culled == 0);
    scene.camera.clip_plane = plane_through({0, 0, 0}, {-1, 0, 0});
    g.frame(scene);
    // Culled too: a copy wholly behind the plane is not drawn at all.
    assert(g.r3d.stats().instances == 1 && g.r3d.stats().culled == 1);
    left = g.at(scene.camera, {-2, 0, 0.5f});
    right = g.at(scene.camera, {2, 0, 0.5f});
    assert(left.r > 200 && left.g < 40);
    assert(right.r < 10 && right.g < 10 && right.b < 10); // gone: the background
    // A plane through the left box keeps what is behind it: the box is cut open, its front face gone, and its inside
    // (back faces, culled) shows the background.
    scene.camera.clip_plane = plane_through({0, 0, 0.1f}, {0, 0, -1});
    g.frame(scene);
    const Rgb open = g.at(scene.camera, {-2, 0, 0.5f});
    assert(open.r < 10 && open.g < 10);
    std::cout << "planar: clip plane\n";
}

// A wide box across x = 0 and a box wholly beyond it, under a plane that keeps x < 0, drawn as each DrawClip3D says.
void test_draw_clip(Gpu& g) {
    const auto seen = [&](DrawClip3D clip, bool clipped) {
        Scene3D scene;
        scene.camera = Camera3D::look_at({0, 0, 8}, {0, 0, 0});
        if (clipped)
            scene.camera.clip_plane = plane_through({0, 0, 0}, {-1, 0, 0});
        const std::array copies{MeshInstance3D{.transform = Mat4f::trs({0, 0, 0}, {}, {3, 1, 1})},
                                MeshInstance3D{.transform = at({3, 0, 0})}};
        assert(scene.draw_instanced(g.box, copies, unlit(Color::rgb(230, 20, 20)), clip));
        assert(scene.draws().size() == 1 && scene.draws()[0].clip == clip);
        g.frame(scene);
        const auto red = [&](Vec3f p) { return g.at(scene.camera, p).r > 200; };
        return std::array{red({-1, 0, 0.5f}), red({1, 0, 0.5f}), red({3, 0, 0.5f})};
    };
    using Seen = std::array<bool, 3>;
    assert((seen(DrawClip3D::camera, false) == Seen{true, true, true}));
    assert((seen(DrawClip3D::camera, true) == Seen{true, false, false}));
    // Never cut, nor culled by the plane.
    assert((seen(DrawClip3D::whole, true) == Seen{true, true, true}));
    assert(g.r3d.stats().instances == 2 && g.r3d.stats().culled == 0);
    // Whole, and only where a clip plane is.
    assert((seen(DrawClip3D::whole_if_cut, true) == Seen{true, true, true}));
    assert((seen(DrawClip3D::whole_if_cut, false) == Seen{false, false, false}));
    // Draws one after another merge only when they say the same.
    Scene3D scene;
    const MeshInstance3D copy{};
    assert(scene.draw_instanced(g.box, std::span(&copy, 1), unlit(colors::white)));
    assert(scene.draw_instanced(g.box, std::span(&copy, 1), unlit(colors::white), DrawClip3D::whole));
    assert(scene.draw_instanced(g.box, std::span(&copy, 1), unlit(colors::white), DrawClip3D::whole));
    assert(scene.draws().size() == 2 && scene.draws()[1].count == 2);
    std::cout << "planar: draw clip\n";
}

// Rendering part of a view (View3D::set_render_size): a lit scene (the sun, ambient occlusion, screen-space
// reflections on a glossy floor, the sky, fog) drawn into the top-left 96 x 64 of the 160 x 120 view is the picture a
// 96 x 64 view of its own shows, to a level or so; a resize renders the whole again; a scene with temporal
// anti-aliasing cannot render a part.
void test_render_part(Gpu& g) {
    constexpr Vec2i part{96, 64};
    Scene3D scene;
    scene.camera = Camera3D::look_at({3, 3, 6}, {0, 0.5f, 0});
    scene.lights.sun.direction = normalize(Vec3f{-0.4f, -1, -0.3f});
    scene.ambient_occlusion.enabled = true;
    scene.ssr.enabled = true;
    scene.sky.enabled = true;
    scene.fog.enabled = true;
    assert(scene.draw(g.floor, Mat4f{}, Material3D{.color = Color::rgb(90, 90, 100), .roughness = 0.1f}));
    assert(scene.draw(g.box, at({0, 0.5f, 0}), Material3D{.color = Color::rgb(220, 60, 40), .roughness = 0.5f}));
    assert(scene.draw(g.box, at({-1.5f, 0.5f, -1}), Material3D{.color = Color::rgb(40, 160, 220)}));
    View3D own = g.r3d.create_view(part, {.samples = 1, .background = colors::black}).value_or({});
    assert(own && g.r3d.can_render_part(g.main, scene));
    assert(g.main.set_render_size(part) && g.main.render_size() == part && g.main.size() == extent);
    const auto read = [&](View3D& view) {
        g.r.clear(colors::black);
        for (int i = 0; i < 3; ++i) // (the reflections read the frame before's picture)
            assert(g.r3d.render(view, scene));
        const Vec2i size = view.size();
        g.r.draw_texture(view.texture(), {0, 0, f32(size.x), f32(size.y)});
        std::vector<u8> pixels;
        Vec2i read_size;
        assert(g.r.read_rgba({0, 0, f32(part.x), f32(part.y)}, pixels, read_size) && read_size == part);
        g.r.present();
        return pixels;
    };
    const auto whole = read(own), in_part = read(g.main);
    int worst = 0;
    for (std::size_t i = 0; i < whole.size(); ++i)
        worst = std::max(worst, std::abs(int(whole[i]) - int(in_part[i])));
    std::cerr << "render part: the worst channel " << worst << " off its own view's\n";
    assert(worst <= 2);
    // Not left at the corner: the box is in it.
    const auto p = scene.camera.project({0, 0.5f, 0.5f}, {0, 0, f32(part.x), f32(part.y)});
    assert(p);
    const u8* red = &in_part[std::size_t(int(p->pos.y) * part.x + int(p->pos.x)) * 4];
    assert(red[0] > red[2] + 40);
    // A resize renders the whole again.
    assert(g.r3d.resize(g.main, {161, 120}) && g.r3d.resize(g.main, extent) && g.main.render_size() == extent);
    // What cannot render a part says so.
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    scene.lights.ray_query_shadow.enabled = true;
    assert(!g.r3d.can_render_part(g.main, scene));
    assert(g.main.set_render_size(part));
    g.r.clear(colors::black);
    assert(g.r3d.render(g.main, scene) && g.main.render_size() == extent);
    g.r.present();
    scene.lights.ray_query_shadow.enabled = false;
#endif
    scene.taa.enabled = true;
    assert(!g.r3d.can_render_part(g.main, scene));
    std::cout << "planar: render part\n";
}

// The passes that read the pre-pass, in a part-rendered view against a view of the part's own size: decals, the
// clouds (bounded by the scene's depth) and their shadow, subsurface scattering.
void test_render_part_features(Gpu& g) {
    constexpr Vec2i part{96, 64};
    const auto features = g.r3d.capabilities();
    std::vector<u8> red(16 * 4, 0);
    for (std::size_t i = 0; i < red.size(); i += 4)
        red[i] = red[i + 3] = 255;
    const Texture paint = g.r.create_texture_from_rgba(red.data(), {4, 4});
    enum class Feature { None, Decal, Clouds, CloudShadow };
    const auto scene_of = [&](Feature feature) {
        Scene3D scene;
        scene.camera = Camera3D::look_at({3, 3, 6}, {0, 0.5f, 0});
        scene.lights.sun.direction = normalize(Vec3f{0.4f, 1, 0.3f});
        scene.sky.enabled = feature != Feature::Decal;
        assert(scene.draw(g.floor, Mat4f{}, Material3D{.color = Color::rgb(140, 140, 150)}));
        assert(scene.draw(g.box, at({0, 0.5f, 0}), Material3D{.color = Color::rgb(220, 220, 210)}));
        assert(scene.draw(g.box, at({-2.5f, 2.5f, -3}), Material3D{.color = Color::rgb(40, 160, 220)}));
        if (feature == Feature::Decal)
            assert(scene.draw_decal({.transform = Mat4f::trs({1.2f, 0, 1.5f}, {}, {1.5f, 1, 1.5f}), .texture = paint}));
        if (feature == Feature::Clouds || feature == Feature::CloudShadow) {
            scene.camera = Camera3D::look_at({3, 1, 6}, {0, 2.5f, 0});
            scene.clouds.enabled = true;
            scene.clouds.coverage = 0.8f;
            scene.clouds.bottom = 4;
            scene.clouds.top = 40;
            scene.clouds.density = 0.4f;
            scene.clouds.shape_scale = 60;
            scene.clouds.detail_scale = 12;
            scene.clouds.weather_scale = 300;
            scene.clouds.shadow_extent = 80;
            scene.clouds.resolution = 1;
            scene.clouds.history = 0;
            scene.clouds.shadows = feature == Feature::CloudShadow;
            scene.ambient_occlusion.enabled = true; // (a pre-pass, whose depth bounds the clouds)
        }
        return scene;
    };
    const auto read = [&](View3D& view, const Scene3D& scene) {
        g.r.clear(colors::black);
        assert(g.r3d.render(view, scene));
        const Vec2i size = view.size();
        g.r.draw_texture(view.texture(), {0, 0, f32(size.x), f32(size.y)});
        std::vector<u8> pixels;
        Vec2i read_size;
        assert(g.r.read_rgba({0, 0, f32(part.x), f32(part.y)}, pixels, read_size) && read_size == part);
        g.r.present();
        return pixels;
    };
    bool ok = true;
    for (const Feature feature : {Feature::Decal, Feature::Clouds, Feature::CloudShadow}) {
        if ((feature == Feature::Decal && !features.decals))
            continue;
        const Scene3D scene = scene_of(feature);
        View3D own = g.r3d.create_view(part, {.samples = 1, .background = colors::black}).value_or({});
        View3D big = g.r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
        assert(own && big && big.set_render_size(part) && g.r3d.can_render_part(big, scene));
        const auto whole = read(own, scene), in_part = read(big, scene);
        // Pixels off by more than a few levels (the clouds' noise differs from frame to frame by less).
        int off = 0, worst = 0, painted = 0;
        for (std::size_t i = 0; i < whole.size(); i += 4) {
            int d = 0;
            for (int c = 0; c < 3; ++c)
                d = std::max(d, std::abs(int(whole[i + c]) - int(in_part[i + c])));
            off += d > 12;
            worst = std::max(worst, d);
            painted += whole[i] > whole[i + 1] + 60;
        }
        std::cerr << "render part with feature " << int(feature) << ": " << off << " pixels off, worst " << worst
                  << '\n';
        ok = ok && off <= part.x * part.y / 100;
        assert(feature != Feature::Decal || painted > 20);
    }
    assert(ok);
    std::cout << "planar: render part with decals and clouds\n";
}

// A clustered mesh drawn DrawClip3D::whole through a camera's clip plane keeps its far half, whichever way its
// clusters are cut (the camera's far plane at infinity leaves the clip plane as the sixth of its planes).
void test_clusters_and_clip(Gpu& g) {
    MeshOptions3D options;
    options.clusters = true;
    const Mesh3D ball = g.r3d.create_mesh(meshes::sphere(1.5f, 128, 64), options).value_or({});
    if (!ball)
        return;
    for (const bool gpu : {false, true}) {
        Scene3D scene;
        scene.camera = Camera3D::look_at({0, 0, 8}, {0, 0, 0});
        scene.camera.clip_plane = plane_through({0, 0, 0}, {-1, 0, 0});
        scene.lod.enabled = true;
        scene.lod.error_pixels = 0.001f; // (the finest clusters: a coarse one spans the plane, and is never behind it)
        scene.debug.gpu_culling = gpu;
        scene.debug.stats_readback = true;
        const MeshInstance3D copy{};
        assert(scene.draw_instanced(ball, std::span(&copy, 1), unlit(Color::rgb(230, 20, 20)), DrawClip3D::whole));
        g.frame(scene);
        const Rgb left = g.at(scene.camera, {-0.8f, 0, 1.0f}), right = g.at(scene.camera, {0.8f, 0, 1.0f});
        std::cerr << "clusters under a clip plane, cut on the " << (gpu ? "GPU" : "CPU") << ": " << left.r << " | "
                  << right.r << ", " << g.r3d.debug_stats().clusters_tested << " clusters looked at\n";
        assert(g.r3d.debug_stats().clusters_tested > 100);
        assert(left.r > 200 && right.r > 200);
    }
    std::cout << "planar: clusters and the clip plane\n";
}

// A mirror floor under a red box: the floor shows the reflection view's picture (the box, and its blue background).
// Scene3D::draw_again (a copy drawn again elsewhere: what is half-way through a portal, at its exit): a skinned copy
// keeps its pose (its joint moves it 1 along X: drawn at x = -2 it shows at -1, again at +1 it shows at +2, not +1); a
// batch's copy is drawn again as a plain one; a copy out of range is refused.
void test_draw_again(Gpu& g) {
    auto skin = meshes::box({0.6f, 0.6f, 0.6f});
    skin.skin.resize(skin.vertices.size());
    const Mesh3D skinned = g.r3d.create_mesh(skin).value_or({});
    assert(skinned);
    Scene3D scene;
    scene.camera = Camera3D::look_at({0, 0, 8}, {0, 0, 0});
    const std::array<Mat4f, 1> pose{Mat4f::translation({1, 0, 0})};
    assert(scene.draw_skinned(skinned, pose, Mat4f::translation({-2, 0, 0}), unlit(Color::rgb(230, 20, 20))));
    auto batch = InstanceBatch3D::create(g.box, {MeshInstance3D{.transform = Mat4f::translation({0, 2, 0})}});
    assert(batch);
    assert(scene.draw_instanced(*batch, unlit(Color::rgb(20, 230, 20))));
    assert(scene.draws().size() == 2);
    assert(scene.draw_again(0, 0, Mat4f::translation({1, 0, 0})));
    assert(scene.draw_again(1, 0, Mat4f::translation({0, -2, 0}), DrawClip3D::whole));
    assert(!scene.draw_again(1, 1, Mat4f::identity()) && !scene.draw_again(9, 0, Mat4f::identity()));
    assert(scene.draws().size() == 4 && scene.draws()[2].skinned && !scene.draws()[3].batch &&
           scene.draws()[3].clip == DrawClip3D::whole);
    g.frame(scene);
    const auto red = [](Rgb c) { return c.r > 200 && c.g < 60; };
    const auto green = [](Rgb c) { return c.g > 200 && c.r < 60; };
    assert(red(g.at(scene.camera, {-1, 0, 0.3f})));   // the copy, posed
    assert(red(g.at(scene.camera, {2, 0, 0.3f})));    // again, posed alike
    assert(!red(g.at(scene.camera, {1, 0, 0.3f})));   // (not unposed)
    assert(green(g.at(scene.camera, {0, -2, 0.5f}))); // the batch's copy, again
    std::cout << "planar: draw again\n";
}

void test_mirror(Gpu& g, const SurfaceShader3D& reflection) {
    const Camera3D eye = Camera3D::look_at({0, 2, 6}, {0, 0, 0});
    const PlanarView3D mirror = mirror_view(eye, plane_through({0, 0, 0}, {0, 1, 0}), aspect);
    // The red box, and the floor as `floor` (none: no floor), seen by `camera`.
    const auto scene_of = [&](const Camera3D& camera, const Material3D* floor) {
        Scene3D scene;
        scene.camera = camera;
        scene.lights.sun.color = {0, 0, 0};
        assert(scene.draw(g.box, at({0, 1, 0}), unlit(Color::rgb(230, 20, 20))));
        if (floor)
            assert(scene.draw(g.floor, Mat4f{}, *floor));
        return scene;
    };
    const Vec3f floor_spot{2.5f, 0, 1.5f};
    const Vec3f box_image{0, -1, 0.5f}; // (the box's near face, mirrored)
    Material3D glass{.color = colors::white, .metallic = 1.0f, .roughness = 0.045f};
    // Without its picture: the sky's hemisphere, no blue.
    g.frame(scene_of(eye, &glass));
    Rgb f = g.at(eye, floor_spot);
    assert(!(f.b > f.r + 60));
    Material3D m = glass;
    m.surface = reflection;
    m.emissive_texture = g.other.texture();
    planar_view_params(m.shader_params, mirror.projector);
    // The mirror is in its own view too: in front of the clip plane, never drawn there (and its picture reads white).
    const Scene3D reflected = scene_of(mirror.camera, &m);
    g.frame(scene_of(eye, &m), &reflected);
    f = g.at(eye, floor_spot);
    const Rgb b = g.at(eye, box_image);
    assert(f.b > 150 && f.r < 80);  // the reflection view's background
    assert(b.r > 150 && b.b < 100); // the box, mirrored
    // A rough mirror leaves it to the environment (past 0.7).
    m.roughness = 0.9f;
    g.frame(scene_of(eye, &m), &reflected);
    f = g.at(eye, floor_spot);
    assert(!(f.b > f.r + 60));
    std::cout << "planar: mirror\n";
}

// A portal at the origin onto a green box 20 m away; a red box behind the exit is clipped from the view.
void test_portal(Gpu& g, const SurfaceShader3D& window) {
    const Camera3D eye = Camera3D::look_at({0, 0, 5}, {0, 0, 0});
    // Both portals face +Z (their front, as PortalPose3D has it).
    const PortalPose3D entry{{0, 0, 0}, {}}, exit{{20, 0, 0}, {}};
    PlanarView3D through = portal_view(eye, entry, exit, aspect);
    Material3D m = unlit(colors::white);
    m.surface = window;
    m.emissive_texture = g.other.texture();
    planar_view_params(m.shader_params, through.projector);
    const auto scene_of = [&](const Camera3D& camera, bool portal) {
        Scene3D scene;
        scene.camera = camera;
        assert(scene.draw(g.box, at({20, 0, 4}), unlit(Color::rgb(20, 230, 20))));
        assert(scene.draw(g.box, at({20, 0, -2}), unlit(Color::rgb(230, 20, 20))));
        if (portal) // (a plane mesh faces +Y: turned to face +Z)
            assert(scene.draw(g.quad, Mat4f::rotation_x(90), m));
        return scene;
    };
    const Scene3D beyond = scene_of(through.camera, false);
    g.frame(scene_of(eye, true), &beyond);
    const Rgb centre = g.at({80, 60});
    assert(centre.g > 150 && centre.r < 80); // the green box, not the red one between the portal's camera and its exit
    // Without the clip plane, the red box hides the green one.
    through.camera.clip_plane = {0, 0, 0, 1};
    const Scene3D unclipped = scene_of(through.camera, false);
    g.frame(scene_of(eye, true), &unclipped);
    assert(g.at({80, 60}).r > 150);
    // A camera 5 cm into it, not yet moved through: the flat surface is behind it and what is behind the portal shows
    // (a blue box there); inside portal_surface_transform's box it still sees through.
    const Camera3D close = Camera3D::look_at({0, 0, -0.05f}, {0, 0, -1});
    const PortalPose3D sized{{0, 0, 0}, {}, {2, 2}};
    PlanarView3D near_view = portal_view(close, sized, exit, aspect);
    planar_view_params(m.shader_params, near_view.projector);
    const Scene3D beyond_close = scene_of(near_view.camera, false);
    const auto close_scene = [&](bool box) {
        Scene3D scene = scene_of(close, false);
        assert(scene.draw(g.box, at({0, 0, -3}), unlit(Color::rgb(20, 20, 230))));
        Material3D surface = m;
        surface.double_sided = box;
        assert(
            scene.draw(box ? g.box : g.quad, box ? portal_surface_transform(sized) : Mat4f::rotation_x(90), surface));
        return scene;
    };
    g.frame(close_scene(false), &beyond_close);
    const Rgb cut = g.at({80, 60});
    assert(cut.b > 150 && cut.g < 80); // behind the portal
    g.frame(close_scene(true), &beyond_close);
    const Rgb whole = g.at({80, 60});
    assert(whole.g > 150 && whole.b < 80); // through it
    std::cout << "planar: portal\n";
}

#if KIN_ENABLE_PHYSICS3D
// ECS planar-view orchestration is built with the 3D physics components.
// Compare the actual entity surface with the mapped camera. Red behind the exit must be clipped,
// red in front of the entry must occlude the picture, and the blue wall fills the rest of the opening.
void test_portal_crossing_picture(Gpu& g, const PlanarSurfaces3D& surfaces) {
    kin::EcsWorld world;
    const PortalPose3D entry{{}, {}, {2, 2}}, exit{{20, 0, 0}, Quatf::axis_angle({0, 1, 0}, 90), {2, 2}};
    auto target = world.raw().entity();
    target.set<WorldTransform3D>({Mat4f::trs(exit.position, exit.rotation, {1, 1, 1})});
    auto door = world.raw().entity();
    door.set<WorldTransform3D>({Mat4f::identity()});
    door.set<Portal3D>({.size = entry.size, .exit = {target.id()}, .stand_in = Color::rgb(220, 0, 220)});
    PlanarViews3D planar{g.r3d, surfaces};
    auto saved = std::move(g.main);
    const ViewOptions3D options{.samples = 1, .background = colors::black, .hdr = true, .exposure = .6f};
    g.main = g.r3d.create_view(extent, options).value_or({});
    const auto compose = [&](Camera3D eye) {
        Scene3D scene;
        scene.camera = eye;
        assert(scene.draw(g.box, at({24, 0, 0}), unlit(Color::rgb(10, 230, 30))));
        assert(scene.draw(g.box, Mat4f::trs({26, 0, 0}, {}, {.25f, 22, 32}), unlit(Color::rgb(20, 40, 230))));
        assert(scene.draw(g.box, at({18, 0, 0}), unlit(Color::rgb(235, 0, 0))));
        return scene;
    };
    for (const Vec3f p : {Vec3f{0, 0, 5}, Vec3f{2.8f, 0, 3}}) {
        const Camera3D eye = Camera3D::look_at(p, {});
        g.frame(compose(portal_view(eye, entry, exit, aspect).camera));
        const auto direct = g.pixels;
        auto scene = compose(eye);
        assert(planar.render(world, scene, extent, options));
        g.frame(scene);
        g.capture(p.x == 0 ? "portal-front" : "portal-oblique");
        int spill = 0, mismatches = 0;
        for (int y = 0; y < extent.y; ++y)
            for (int x = 0; x < extent.x; ++x) {
                const Vec2f pixel{x + .5f, y + .5f};
                const auto i = std::size_t(y * extent.x + x) * 4;
                if (!ray_through_portal(eye.ray(pixel, rect), entry, exit)) {
                    spill += std::max({g.pixels[i], g.pixels[i + 1], g.pixels[i + 2]}) > 8;
                } else {
                    for (int c = 0; c < 3; ++c)
                        mismatches += std::abs(int(g.pixels[i + c]) - direct[i + c]) > 5;
                }
            }
        assert(spill < 8 && mismatches < 32); // allow a few samples on raster edges
    }
    auto blocked = compose(Camera3D{.position = {0, 0, 4}});
    assert(blocked.draw(g.box, at({0, 0, 1}), unlit(Color::rgb(250, 40, 20))));
    assert(planar.render(world, blocked, extent, options));
    g.frame(blocked);
    const Rgb front = g.at({80, 60});
    assert(front.r > 170 && front.b < 25);

    // The eye leads the body. Keep its picture through the plane, then move to the exit with
    // the traveller. On return the retained portal view must start a fresh temporal history.
    const auto step = portal_step(world, {0, 0, .05f}, {0, 0, -.05f});
    assert(step);
    const Camera3D moved{.position = step->position, .rotation = step->turn};
    g.frame(compose(moved));
    const Rgb reference = g.at({80, 60});
    assert(reference.g > 170 && reference.r < 20);
    g.main.reset_history();
    const auto check = [&](Camera3D eye, bool linked, bool reset = false) {
        auto scene = compose(eye);
        scene.taa.enabled = g.r3d.capabilities().temporal_aa;
        assert(planar.render(world, scene, extent, options));
        assert(planar.views_rendered() == (linked ? 1u : 0u));
        if (linked && scene.taa.enabled)
            assert(g.r3d.debug_stats().taa_reset == reset);
        g.frame(scene);
        const Rgb center = g.at({80, 60});
        assert(std::abs(center.g - reference.g) <= 5 && center.r < 20 && center.b < 25);
    };
    check(Camera3D{.position = {0, 0, .2f}}, true, true);
    check(Camera3D{.position = {0, 0, .025f}}, true);
    check(Camera3D{.position = {0, 0, .0001f}}, true);
    check(Camera3D{.position = {}}, true);
    g.capture("portal-plane");
    check(Camera3D{.position = {0, 0, -.05f}}, true);
    check(moved, false);
    g.capture("portal-crossed");
    check(Camera3D{.position = {0, 0, -.05f}}, true, true);
    check(Camera3D{.position = {0, 0, -.22f}}, true);
    for (const auto& away : {Camera3D{.position = {0, 0, -.32f}}, Camera3D{.position = {1.18f, 0, -.05f}},
                             Camera3D{.position = {0, 1.18f, -.05f}}, Camera3D::look_at({0, 0, -.05f}, {})}) {
        auto scene = compose(away);
        assert(planar.render(world, scene, extent, options));
        assert(planar.views_rendered() == 0);
    }
    g.main = std::move(saved);
}

// The mirror is outside the main camera's view, but visible through the portal. Its picture must be made for the
// portal's camera: the green box's reflected image is below the floor, apart from the box seen directly above it.
void test_mirror_through_portal(Gpu& g, const PlanarSurfaces3D& surfaces) {
    for (const bool water : {false, true}) {
        kin::EcsWorld world;
        auto exit = world.raw().entity();
        exit.set<WorldTransform3D>({Mat4f::translation({20, 1, 0})});
        auto entry = world.raw().entity();
        entry.set<WorldTransform3D>({Mat4f::translation({0, 1, 0})});
        entry.set<Portal3D>({.size = {4, 4}, .exit = {exit.id()}});
        auto floor = world.raw().entity();
        floor.set<WorldTransform3D>({Mat4f::trs({20, 0, 3}, Quatf::axis_angle({1, 0, 0}, -90), {1, 1, 1})});
        Mirror3D surface{.size = {8, 8}, .color = colors::white};
        surface.metallic = water ? 0.0f : 1.0f;
        surface.refraction = water ? 1.0f : 0.0f;
        surface.refraction_distortion = 0;
        surface.murk_depth = 100;
        floor.set<Mirror3D>(surface);
        PlanarViews3D planar{g.r3d, surfaces};
        Scene3D scene;
        scene.lights.sun.color = scene.lights.ambient = {0, 0, 0};
        const auto compose = [&](float x) {
            scene.clear();
            assert(scene.portals.empty());
            scene.camera = Camera3D::look_at({x, 2, 6}, {0, 0, 0});
            assert(scene.draw(g.box, at({20, water ? -1.0f : 1.0f, 4}), unlit(Color::rgb(20, 230, 20))));
        };
        compose(-0.4f);
        PlanarViews3D stand_ins{g.r3d, {.window = surfaces.window}};
        assert(stand_ins.render(world, scene, extent, {.samples = 1, .background = colors::black}));
        g.frame(scene);
        assert(g.at(scene.camera, {0, -1, -4}).g < 175);
        g.capture(water ? "water-stand-in" : "mirror-stand-in");
        // Move the eye too: a picture made for the main camera or the previous portal camera gives the wrong image.
        for (const float x : {-0.4f, 0.4f}) {
            compose(x);
            assert(planar.render(world, scene, extent, {.samples = 1, .background = colors::black}));
            assert(scene.portals.size() == 1);
            g.frame(scene);
            const Rgb reflected = g.at(scene.camera, {0, -1, -4});
            std::cerr << (water ? "water" : "mirror") << " through portal x=" << x << ": " << reflected.r << ','
                      << reflected.g << ',' << reflected.b << '\n';
            assert(reflected.g > 175 && reflected.g > reflected.r + 80 && reflected.g > reflected.b + 80);
            assert(planar.views_rendered() == (water ? 3u : 2u));
            if (x < 0)
                g.capture(water ? "water-through-portal" : "mirror-through-portal");
        }
        // The floor is visible only through the portal. Looking away and back should reuse its
        // targets (including the water's second picture), but removing it should release them.
        const auto look = [&](bool away) {
            compose(.4f);
            if (away)
                scene.camera = Camera3D::look_at({0, 2, 6}, {0, 2, 9});
            assert(planar.render(world, scene, extent, {.samples = 1, .background = colors::black}));
            if (away)
                assert(planar.views_rendered() == 0);
        };
        look(true);
        const auto hidden = g.r.backend_stats().gpu_memory;
        look(false);
        assert(planar.views_rendered() == (water ? 3u : 2u));
        if (hidden.available)
            assert(g.r.backend_stats().gpu_memory.allocations == hidden.allocations);
        g.frame(scene);
        assert(g.at(scene.camera, {0, -1, -4}).g > 175);
        look(true);
        const auto kept = g.r.backend_stats().gpu_memory;
        if (water) {
            // A pool that stays out of sight must eventually give back both pictures.
            for (int i = 1; i < 120; ++i)
                look(true);
        } else {
            floor.remove<Mirror3D>();
            look(true);
            floor.set<Mirror3D>(surface);
        }
        if (kept.available)
            assert(g.r.backend_stats().gpu_memory.active_payload_bytes() < kept.active_payload_bytes());
        if (g.r3d.capabilities().temporal_upscaling) {
            // The same planar renderer can switch back to native pictures when TAA is disabled. Reusing a
            // scaled cached view here would fail rendering because reconstruction requires TAA.
            PlanarViews3D scaled_planar{g.r3d, surfaces};
            scene.taa.enabled = true;
            // Cached portal/reflection views must adopt a changed history density without changing shading scale.
            for (const float density : {1.f, 1.5f, 2.f, 1.f}) {
                compose(0);
                assert(
                    scaled_planar.render(world, scene, extent,
                                         {.samples = 1, .render_scale = 2.f / 3.f, .temporal_history_scale = density}));
                assert(g.r3d.debug_stats().taa_dispatches == (density > 1.f ? 2u : 1u));
                g.frame(scene);
                assert(g.at(scene.camera, {0, -1, -4}).g > 175);
            }
            scene.taa.enabled = false;
            compose(0);
            assert(scaled_planar.render(world, scene, extent, {.samples = 1}));
            g.frame(scene);
            assert(g.at(scene.camera, {0, -1, -4}).g > 175);
        }
    }
    std::cout << "planar: mirror and water through portal\n";
}
#endif

// Compare the real link (no physical frame) to the source room unfolded through the opening.
// In the reference, ordinary local shadows cast by four slabs give the expected footprint.
void test_portal_lamps(Gpu& g) {
    if (!g.r3d.capabilities().local_shadows)
        return;
    const PortalPose3D entry{{}, {}, {2, 2}}, exit{{20, 0, 0}, Quatf::axis_angle({0, 1, 0}, 90), {2, 2}};
    const SpotLightSource3D lamp{.position = {22, 0, 0},
                                 .direction = {-1, 0, 0},
                                 .color = {10, 10, 10},
                                 .radius = 8,
                                 .inner_angle = 8,
                                 .outer_angle = 32,
                                 .shadow_enabled = true};
    SpotLightSource3D image = lamp;
    image.position = portal_point(exit, entry, lamp.position);
    image.direction = portal_rotation(exit, entry).rotate(lamp.direction);
    const auto room = [&](bool spot, const SpotLightSource3D& light, f32 wall_angle = 0.f) {
        Scene3D scene;
        scene.camera = Camera3D::look_at({0, 0, 1.5f}, {0, 0, 2});
        scene.camera.projection = Projection3D::Orthographic;
        scene.camera.height = 6;
        scene.camera.clip_plane = {0, 0, 1, -1.3f}; // only the white wall, with the frame casting behind us
        scene.lights.sun.color = scene.lights.ambient = {0, 0, 0};
        scene.lights.local_shadow_resolution = 256;
        scene.lights.cache_shadows = true;
        if (spot)
            scene.add_spot_light(light);
        else
            scene.add_point_light({.position = light.position,
                                   .color = light.color,
                                   .radius = light.radius,
                                   .shadow_enabled = light.shadow_enabled,
                                   .shadow_softness = light.shadow_softness});
        const auto turn = Quatf::axis_angle({0, 1, 0}, wall_angle);
        const auto wall = Mat4f::trs(Vec3f{0, 0, 2} + turn.rotate({0, 0, .125f}), turn, {9, 7, .25f});
        assert(scene.draw(g.box, wall, {.color = colors::white}));
        return scene;
    };
    for (bool spot : {false, true}) {
        for (bool linked : {false, true}) {
            for (int blocker : {0, 1, 2}) {
                auto scene = room(spot, linked ? lamp : image);
                const auto cast = [&](Vec3f position, Vec3f size) {
                    assert(scene.draw(g.box, Mat4f::trs(position, {}, size), {.color = colors::black}));
                };
                if (linked) {
                    scene.portals.push_back({entry, exit});
                    // Behind each opening. Neither of these should block the transported path.
                    cast({19, 0, 0}, {.1f, 4, 4});
                    cast({0, 0, -1}, {4, 4, .1f});
                } else {
                    for (float sign : {-1.f, 1.f}) {
                        cast({sign * 3, 0, 0}, {4, 10, .02f});
                        cast({0, sign * 3, 0}, {2, 4, .02f});
                    }
                }
                if (blocker == 1) {
                    if (linked)
                        cast({21, 0, 0}, {.1f, .4f, .4f});
                    else
                        cast(portal_point(exit, entry, {21, 0, 0}), {.4f, .4f, .1f});
                }
                if (blocker == 2)
                    cast({0, 0, 1}, {.4f, .4f, .1f});
                g.frame(scene);
                if (linked) {
                    const int first = g.at({80, 60}).r;
                    g.frame(scene);
                    assert(g.r3d.debug_stats().local_shadow_cached >= 2);
                    assert(std::abs(first - g.at({80, 60}).r) <= 2);
                }
                g.capture(std::string(spot ? "portal-spot-" : "portal-point-") + (linked ? "linked-" : "") +
                          std::to_string(blocker));
                for (float x : {0.f, 1.5f, 2.5f}) {
                    const Vec3f sample{x, 0, 2};
                    const auto path = ray_through_portal({sample, normalize(image.position - sample)}, entry, exit);
                    assert(bool(path) == (x < 2)); // the opening halfway along the path projects to twice its width
                    const int got = g.at(scene.camera, sample).r;
                    if (!path || (blocker && x == 0)) {
                        assert(got <= 5);
                        continue;
                    }
                    const float remaining = length(lamp.position - path->ray.origin);
                    assert(length(path->ray.at(remaining) - lamp.position) < 1e-4f);
                    const Vec3f mapped = portal_point(entry, exit, sample);
                    const float distance = path->distance + remaining;
                    assert(near(distance, std::sqrt(16 + x * x)));
                    const float falloff = spot ? spot_attenuation(lamp, mapped)
                                               : point_attenuation(lamp.position, lamp.radius, lamp.size, mapped);
                    // White wall response as in test_gpu_spot_cone_matches_cpu, times the incidence cosine.
                    const float lit = .966f * lamp.color.r * falloff * 4 / distance;
                    assert(std::abs(got - int(std::lround(255 * linear_to_srgb(lit)))) <= 5);
                }
            }
        }
        auto scene = room(spot, lamp);
        scene.debug.light_grid = false;
        g.frame(scene);
        assert(g.at({80, 60}).r < 5);
        scene.portals.push_back({entry, exit});
        g.frame(scene);
        assert(g.at({80, 60}).r > 185);
        // A second opening interrupts either segment, even though its exit has no lamp.
        for (const PortalPose3D stop :
             {PortalPose3D{{21, 0, 0}, exit.rotation, {2, 2}}, PortalPose3D{{0, 0, 1}, {}, {2, 2}}}) {
            scene.portals.push_back({stop, {{50, 0, 0}, {}, {2, 2}}});
            g.frame(scene);
            assert(g.at({80, 60}).r < 5);
            scene.portals.pop_back();
        }
        auto bare = lamp;
        bare.shadow_enabled = false;
        scene = room(spot, bare);
        scene.portals.push_back({entry, exit});
        scene.portals[0].exit.size.x = .5f;
        g.frame(scene);
        assert(g.at({80, 60}).r > 185 && g.at(scene.camera, {1, 0, 2}).r < 5);
        assert(g.r3d.debug_stats().local_shadow_maps == 0);
        bare.radius = 3.9f;
        scene = room(spot, bare);
        scene.portals.push_back({entry, exit});
        g.frame(scene);
        assert(g.at({80, 60}).r < 5); // distance includes both segments

        // The last pixel inside the opening fades with the shadow filter. Never light the
        // first one outside, and keep the interior unchanged.
        const auto rim = [&](float softness) {
            auto filtered = lamp;
            filtered.shadow_softness = softness;
            auto edge = room(spot, filtered);
            edge.portals.push_back({entry, exit});
            g.frame(edge);
            assert(g.at({80, 60}).r > 185 && g.at({120, 60}).r == 0);
            return g.at({119, 60}).r;
        };
        const int tight = rim(.25f), normal = rim(1), wide = rim(2);
        assert(tight > normal + 5 && normal > wide + 5 && wide > 0);
        const f32 full_pixel = srgb_to_linear(g.at({80, 60}).r / 255.f);

        // A 2 cm slit tilted across the beam. Keep the lamp's image fixed and zoom
        // in enough to see the lit centre and both edges at 70 degrees.
        for (bool horizontal : {false, true}) {
            auto slit = entry;
            slit.rotation = Quatf::axis_angle(horizontal ? Vec3f{1, 0, 0} : Vec3f{0, 1, 0}, 70);
            slit.size = horizontal ? Vec2f{2, .02f} : Vec2f{.02f, 2};
            auto source = lamp;
            source.position = portal_point(slit, exit, image.position);
            source.direction = portal_rotation(slit, exit).rotate(image.direction);
            auto narrow = room(spot, source);
            narrow.camera.height = .6f;
            narrow.portals.push_back({slit, exit});
            g.frame(narrow);
            assert(g.at({80, 60}).r > 185);
            for (float side : {-3.f, 3.f})
                assert(g.at(horizontal ? Vec2f{80, 60 + side} : Vec2f{80 + side, 60}).r == 0);
            const Vec3f blocker = portal_point(slit, exit, {0, 0, -1});
            assert(narrow.draw(g.box, Mat4f::trs(blocker, {}, {.2f, .2f, .2f}), {.color = colors::black}));
            g.frame(narrow);
            assert(g.at({80, 60}).r < 5);
        }

        // The beam projects to 0.8 pixels. Moving it a pixel should redistribute
        // the light between neighbours without switching the whole beam on and off.
        for (int step = 0; step <= 8; ++step) {
            auto slit = entry;
            slit.position.x = .05f * step / 8;
            slit.size.x = .02f;
            auto thin = room(spot, lamp);
            thin.debug.light_grid = spot;
            thin.portals.push_back({slit, exit});
            g.frame(thin);
            const auto energy = [&] {
                f32 sum = 0;
                for (int x = 77; x <= 82; ++x)
                    sum += srgb_to_linear(g.at({f32(x), 60}).r / 255.f);
                return sum / full_pixel;
            };
            assert(std::abs(energy() - .8f) < .06f);
            assert(thin.draw(g.box, Mat4f::trs({21, 0, 0}, {}, {.25f, 1, 1}), {.color = colors::black}));
            g.frame(thin);
            assert(energy() < .01f);
        }

        // Pan across a 45-degree beam 0.8 pixels wide. At the start it cuts
        // two equal triangles from the pixel. Then cover the positive half
        // with a 5 mm strip midway between the source and its opening.
        auto diagonal = entry;
        diagonal.rotation = Quatf::axis_angle({0, 0, 1}, 45);
        diagonal.size.x = .02f;
        const auto corner = [](f32 distance) {
            const f32 side = std::max(0.f, 1.f - std::sqrt(2.f) * distance);
            return .5f * side * side;
        };
        for (f32 pan : {0.f, .125f, .25f, .375f, .5f}) {
            auto thin = room(spot, lamp);
            thin.debug.light_grid = spot;
            thin.camera.position += diagonal.rotation.rotate({.05f * pan, 0, 0});
            thin.portals.push_back({diagonal, exit});
            const auto coverage = [&] {
                g.frame(thin);
                return srgb_to_linear(g.at({79, 60}).r / 255.f) / full_pixel;
            };
            const f32 area = pan <= .4f ? 1 - corner(.4f - pan) : corner(pan - .4f);
            assert(std::abs(coverage() - (area - corner(pan + .4f))) < .025f);
            assert(thin.draw(g.box, Mat4f::trs({21, 0, .0025f}, {}, {.001f, 1, .005f}), {.color = colors::black}));
            assert(std::abs(coverage() - (corner(pan) - corner(pan + .4f))) < .075f);
        }

        // A 1 cm square casts a 0.4 by 0.4 pixel diamond. Centre it on the row
        // and pan by a pixel. Normalise against the same wall in the unfolded
        // room so a steep wall's shading cannot hide spurious self-shadowing.
        diagonal.size = {.01f, .01f};
        for (f32 slope : {0.f, 60.f}) {
            auto source = image;
            source.shadow_enabled = false;
            auto reference = room(spot, source, slope);
            reference.camera.position += Vec3f{.025f, .025f, 0};
            g.frame(reference);
            const f32 white = srgb_to_linear(g.at({80, 60}).r / 255.f);
            assert(white > .1f);
            for (int step = 0; step <= 4; ++step) {
                auto tiny = room(spot, lamp, slope);
                tiny.camera.position = reference.camera.position + Vec3f{.05f * step / 4, 0, 0};
                tiny.portals.push_back({diagonal, exit});
                const auto energy = [&] {
                    g.frame(tiny);
                    return (srgb_to_linear(g.at({80, 60}).r / 255.f) + srgb_to_linear(g.at({81, 60}).r / 255.f)) /
                           white;
                };
                assert(std::abs(energy() - .16f) < .02f);
                assert(tiny.draw(g.box, Mat4f::trs({21, 0, 0}, {}, {.001f, .01f, .01f}), {.color = colors::black}));
                assert(energy() < .005f);
            }
        }

        // Sweep a quarter-width strip across a 0.8-pixel diamond. At grazing
        // incidence the light changes gradually while the strip stays inside.
        diagonal.size = {.02f, .02f};
        const auto energy = [&](const Scene3D& scene) {
            g.frame(scene);
            f32 sum = 0;
            for (int y = 58; y <= 61; ++y)
                for (int x = 78; x <= 81; ++x)
                    sum += srgb_to_linear(g.at({f32(x), f32(y)}).r / 255.f);
            return sum;
        };
        const auto grazing = [&](f32 tilt, f32 pan) {
            auto scene = room(spot, lamp, tilt);
            scene.camera.position = {.05f * (.25f + pan), .05f * (.375f + .5f * pan), .4f};
            scene.camera.clip_plane.w = -.5f;
            scene.portals.push_back({diagonal, exit});
            return scene;
        };
        const f32 clear = energy(grazing(80, 0));
        assert(clear > .04f);
        f32 previous = 0;
        for (int step = -8; step <= 8; ++step) {
            auto scene = grazing(80, 0);
            const f32 z = .01f * step * 1.25f / 32;
            assert(scene.draw(g.box, Mat4f::trs({21, 0, z}, {}, {.001f, 1, .0025f}), {.color = colors::black}));
            const f32 light = energy(scene) / clear;
            assert(light > .6f && light < .9f);
            if (step > -8)
                assert(std::abs(light - previous) < .1f);
            previous = light;
        }

        // A strip tilted along a row of staggered samples used to switch
        // several of them together during a pan across the beam centre.
        const auto tilt = Quatf::axis_angle({1, 0, 0}, 14);
        const auto across = tilt.rotate({0, 0, 1});
        const f32 travel = .01f * (std::abs(across.z) + std::abs(across.y) + .25f);
        for (int step = -8; step <= 8; ++step) {
            const f32 pan = step / 64.f;
            auto scene = grazing(75, pan);
            const auto centre = Vec3f{21, 0, 0} + across * (travel * pan);
            assert(scene.draw(g.box, Mat4f::trs(centre, tilt, {.001f, 1, .0025f}), {.color = colors::black}));
            const f32 light = energy(scene);
            assert(light > .04f);
            if (step > -8)
                assert(std::abs(light - previous) < .2f * previous);
            previous = light;
        }

        // Only the ends of the slit move, well outside the crop. Even a
        // gradual grid change can make the stationary shadow drift.
        for (bool rolled : {false, true}) {
            f32 initial = 0;
            int last = 0;
            for (int step = 0; step <= 20; ++step) {
                auto scene = room(spot, lamp);
                scene.camera.position += Vec3f{.0125f, .01875f, 0};
                auto slit = entry;
                slit.size = {.02f, .56f + .025f * step};
                if (rolled) {
                    slit.rotation = Quatf::axis_angle({0, 0, 1}, 45);
                    slit.size.y *= std::sqrt(2.f);
                }
                scene.portals.push_back({slit, exit});
                const Vec3f centre{21, 0, rolled ? .0006f : -.0031f};
                assert(scene.draw(g.box, Mat4f::trs(centre, {}, {.001f, 2, .0025f}), {.color = colors::black}));
                const f32 light = energy(scene);
                if (!step)
                    initial = light;
                assert(initial > .1f && std::abs(light - initial) < .02f * initial);
                if (!rolled) {
                    const int red = g.at({80, 60}).r;
                    assert(red > 110 && red < 160);
                    if (step)
                        assert(std::abs(red - last) <= 3);
                    last = red;
                }
            }
        }

        // Grow both dimensions around a fixed strip. The ends stay outside
        // the four rows. Each sees the slit width minus the 0.2 px strip.
        for (int step = 0; step <= 16; ++step) {
            const f32 t = step / 16.f;
            const f32 width = .6f + 1.6f * t;
            auto scene = room(spot, lamp);
            scene.camera.position += Vec3f{.0125f, .01875f, 0};
            auto slit = entry;
            slit.size = {.025f * width, .4f + .9f * t};
            scene.portals.push_back({slit, exit});
            assert(scene.draw(g.box, Mat4f::trs({21, 0, 0}, {}, {.001f, 2, .0025f}), {.color = colors::black}));
            const f32 lit_width = energy(scene) / (4 * full_pixel);
            assert(std::abs(lit_width - (width - .2f)) < .05f);
        }

        // Roll a horizontal slit past the change of shadow filter. A thin
        // strip moves with the opening and stays inside it throughout.
        for (bool moving : {false, true}) {
            f32 last = 0;
            for (int step = -12; step <= 12; ++step) {
                auto scene = room(spot, lamp);
                scene.camera.position += Vec3f{.0125f, .01875f, 0};
                auto slit = entry;
                slit.rotation = Quatf::axis_angle({0, 0, 1}, 90.f + step / 64.f);
                slit.size = {.02f, 1.3f};
                scene.portals.push_back({slit, exit});
                const f32 z = moving ? -.0031f + .004f * step / 64.f : 0.f;
                assert(scene.draw(g.box, Mat4f::trs({21, 0, z}, {}, {.001f, 2, .0025f}), {.color = colors::black}));
                const f32 fraction = energy(scene) / (4 * .8f * full_pixel);
                assert(std::abs(fraction - .75f) < .06f);
                if (step != -12)
                    assert(std::abs(fraction - last) < (moving ? .045f : .015f));
                last = fraction;
            }
        }

        // A strip exactly covering the slit must also block the last
        // fraction of a pixel, including the bilinear filter at the edge.
        for (f32 pan : {.375f, .625f}) {
            auto scene = room(spot, lamp);
            scene.camera.position += Vec3f{.05f * pan, .025f * pan, 0};
            auto slit = entry;
            slit.size.x = .02f;
            scene.portals.push_back({slit, exit});
            assert(scene.draw(g.box, Mat4f::trs({21, 0, 0}, {}, {.001f, 1, .01f}), {.color = colors::black}));
            assert(energy(scene) == 0.f);
        }

        // Follow a dim lamp from the source room through the plane into the receiver.
        // The unfolded lamp supplies a nonsaturated reference on both sides.
        for (float z : {-.5f, -.002f, 0.f, .002f, .5f}) {
            auto unfolded = image;
            unfolded.position = {0, 0, z};
            unfolded.color = {.75f, .75f, .75f};
            g.frame(room(spot, unfolded));
            const int expected = g.at({100, 60}).r;
            auto crossing = unfolded;
            if (z < 0) {
                crossing.position = portal_point(entry, exit, unfolded.position);
                crossing.direction = lamp.direction;
            }
            auto linked = room(spot, crossing);
            linked.portals.push_back({entry, exit});
            g.frame(linked);
            assert(std::abs(g.at({100, 60}).r - expected) <= 2);
        }

        // Move the lamp sideways. A fixed source blocker lies on the centre ray only at the
        // middle position. Pack the projected map alongside the smaller of two ordinary spots.
        for (f32 z : {0.f, .8f, 0.f}) {
            auto moving = lamp;
            moving.position.z = z;
            scene = room(spot, moving);
            scene.portals.push_back({entry, exit});
            scene.lights.local_shadow_resolution = 128;
            scene.add_spot_light({.position = {-2, 0, 1},
                                  .direction = {0, 0, 1},
                                  .radius = 1.5f,
                                  .shadow_enabled = true,
                                  .shadow_resolution = 256});
            scene.add_spot_light({.position = {2, 0, 1},
                                  .direction = {0, 0, 1},
                                  .radius = 1.5f,
                                  .shadow_enabled = true,
                                  .shadow_resolution = 128});
            assert(scene.draw(g.box, Mat4f::trs({21, 0, .6f}, {}, {.1f, .4f, .24f}), {.color = colors::black}));
            g.frame(scene);
            const int centre = g.at({80, 60}).r;
            assert(z == 0 ? centre > 185 : centre < 5);
            if (z > 0) {
                assert(g.at(scene.camera, {1, 0, 2}).r > 30);
                g.capture(spot ? "portal-spot-offset" : "portal-point-offset");
            }
        }

        // A straight ray through the opening is replaced only if the opening is between
        // receiver and lamp. The same opening beyond the lamp must leave the pixel alone.
        auto direct = room(spot, image);
        direct.portals.push_back({entry, exit});
        g.frame(direct);
        assert(g.at({80, 60}).r < 5);
        direct.portals[0].entry.position.z = -3;
        g.frame(direct);
        assert(g.at({80, 60}).r > 185);
    }
    // An ordinary spot takes the first map. A blocker covers both contenders, so the
    // colour that disappears identifies the last map's owner. Keep IDs across reordering.
    const auto contest = [&](float green, bool reverse, u32 budget = 2) {
        auto scene = room(false, lamp);
        scene.lights.points.clear();
        scene.portals.push_back({entry, exit});
        scene.lights.max_shadowed_spots = budget;
        scene.add_spot_light({.position = {-2, 0, 1}, .direction = {0, 0, 1}, .radius = 1.5f, .shadow_enabled = true});
        scene.add_point_light(
            {.position = {22, 0, -.8f}, .color = {10, 0, 0}, .radius = 8, .shadow_enabled = true, .id = 1});
        scene.add_point_light(
            {.position = {22, 0, .8f}, .color = {0, green, 0}, .radius = 8, .shadow_enabled = true, .id = 2});
        if (reverse)
            std::swap(scene.lights.points[0], scene.lights.points[1]);
        for (u32 id = 3; id <= 15; ++id)
            scene.add_point_light(
                {.position = lamp.position, .color = {0, 0, .1f}, .radius = 8, .shadow_enabled = true, .id = id});
        assert(scene.draw(g.box, Mat4f::trs({21, 0, 0}, {}, {.1f, 2, 2}), {.color = colors::black}));
        g.frame(scene);
        assert(g.r3d.debug_stats().spot_slot[0] >= 0);
        return g.at({80, 60});
    };
    const auto first = contest(9.8f, false);
    const auto close = contest(10.2f, true);
    assert(first.r < 5 && close.r < 5 && first.g > 150 && close.g > 150);
    assert(g.r3d.debug_stats().local_shadow_cached >= 2);
    const auto stronger = contest(16, false);
    assert(stronger.r > 150 && stronger.g < 5);
    const auto taken = contest(16, true, 1);
    assert(taken.r > 150 && taken.g > 150);
    std::cout << "planar: point and spot lamps through portals\n";
}

// The same quarter turn for fog and diffuse bounce. In the unfolded reference the real lamp
// sits where its image would be, with no portal. Neither camera sees the light hitting a wall.
void test_portal_lamp_transport(Gpu& g) {
    const PortalPose3D entry{{}, {}, {2, 2}}, exit{{8, 0, 0}, Quatf::axis_angle({0, 1, 0}, 90), {2, 2}};
    enum class Path {
        Reference,
        Unlinked,
        Linked,
        SourceBlocked,
        ReceiverBlocked,
        SecondLink,
        Narrow,
        Disabled,
        Intercepted,
        FullSpots
    };
    const auto room = [&](bool fog, bool spot, Path path) {
        Scene3D scene;
        scene.lights.sun.color = scene.lights.ambient = {0, 0, 0};
        scene.lights.local_shadow_resolution = 256;
        const Material3D black{.color = colors::black};
        if (fog) {
            scene.camera = Camera3D::look_at({0, 0, 1.15f}, {0, 0, 3}, 60);
            scene.fog = {.enabled = true, .density = .3f, .colour = {0, 0, 0}};
            scene.fog.volumetric = {.enabled = true,
                                    .anisotropy = 0,
                                    .distance = 3,
                                    .tile = 4,
                                    .slices = 48,
                                    .history = 0,
                                    .sun_and_moon = false};
            assert(scene.draw(g.box, Mat4f::trs({0, 0, 5}, {}, {12, 10, .25f}), unlit(colors::black)));
        } else {
            // The wall behind the camera bounces onto the front of a panel beside the entry.
            // Both the real lamp and its image are behind that panel. No shadow map is needed.
            scene.camera = Camera3D::look_at({2, 0, 1.35f}, {2, 0, 0});
            scene.global_illumination = {.enabled = path != Path::Disabled,
                                         .area = {{-6, -4, -6}, {14, 4, 6}},
                                         .cell = .25f,
                                         .levels = 1,
                                         .side = 96,
                                         .height = 32};
            scene.global_illumination.probes.per_render = 2048;
            scene.global_illumination.probes.rays = 128;
            assert(scene.draw(g.box, Mat4f::trs({0, 0, 2.125f}, {}, {3.5f, 3.5f, .25f}), {.color = colors::white}));
            assert(scene.draw(g.box, Mat4f::trs({2, 0, .25f}, {}, {1.5f, 1.5f, .25f}), {.color = colors::white}));
        }
        SpotLightSource3D lamp{.position = {10, 0, 0},
                               .direction = {-1, 0, 0},
                               .color = {12, 48, 4},
                               .radius = 7,
                               .inner_angle = 6,
                               .outer_angle = 24,
                               .volumetric = path == Path::Disabled ? 0.f : 2.f,
                               .shadow_enabled = fog};
        if (path == Path::Reference || path == Path::Intercepted) {
            lamp.position = portal_point(exit, entry, lamp.position);
            lamp.direction = portal_rotation(exit, entry).rotate(lamp.direction);
        }
        if (path != Path::Reference && path != Path::Unlinked) {
            scene.portals.push_back({entry, exit});
            if (path == Path::Narrow)
                scene.portals.back().exit.size = {.15f, .15f};
        }
        if (spot)
            scene.add_spot_light(lamp);
        else
            scene.add_point_light({.position = lamp.position,
                                   .color = lamp.color,
                                   .radius = lamp.radius,
                                   .volumetric = lamp.volumetric,
                                   .shadow_enabled = lamp.shadow_enabled});
        if (path == Path::FullSpots) {
            // Fill the view's spot block with lamps too short to light either surface.
            for (int i = 0; i < 16; ++i)
                scene.add_spot_light({.position = scene.camera.position, .direction = {0, 0, -1}, .radius = .25f});
        }
        if (path == Path::SourceBlocked)
            assert(scene.draw(g.box, Mat4f::trs({9, 0, 0}, {}, {.25f, 3, 3}), black));
        if (path == Path::ReceiverBlocked)
            assert(scene.draw(g.box, Mat4f::trs({0, 0, .75f}, {}, {3, 3, .25f}), black));
        if (path == Path::SecondLink) {
            // A second opening interrupts the source segment even with no geometry in its way.
            scene.portals.push_back(
                {{{9, 0, 0}, Quatf::axis_angle({0, 1, 0}, -90), {3, 3}}, {{25, 0, 0}, exit.rotation, {3, 3}}});
        }
        return scene;
    };
    for (bool fog : {true, false}) {
        if (fog && !g.r3d.capabilities().local_shadows)
            continue;
        for (bool spot : {false, true}) {
            const auto shot = [&](Path path, const char* name) {
                auto scene = room(fog, spot, path);
                g.accumulate(scene, scene.global_illumination.enabled ? 64 : 1, fog);
                if (path == Path::FullSpots)
                    assert(g.r3d.debug_stats().spots >= 16);
                const std::string label = std::string(fog ? "fog-" : "bounce-") + (spot ? "spot-" : "point-") + name;
                g.capture(label);
                const auto centre = g.at({80, 60});
                std::cerr << label << " " << centre.r << ',' << centre.g << ',' << centre.b << " edge "
                          << g.at({140, 60}).g << '\n';
                return centre.g;
            };
            const int reference = shot(Path::Reference, "reference");
            const int linked = shot(Path::Linked, "linked");
            const int edge = g.at({140, 60}).g;
            const int unlinked = shot(Path::Unlinked, "unlinked");
            const int intercepted = shot(Path::Intercepted, "intercepted");
            const int source = shot(Path::SourceBlocked, "source");
            const int receiver = shot(Path::ReceiverBlocked, "receiver");
            const int second = shot(Path::SecondLink, "second-link");
            const int disabled = shot(Path::Disabled, "disabled");
            const int narrow = shot(Path::Narrow, "narrow");
            assert(linked > 25 && std::abs(linked - reference) <= 12);
            assert(unlinked < 8 && disabled < 8 && source < 8 && receiver < 8 && intercepted < 8 && second < 8);
            if (fog) {
                assert(std::abs(narrow - linked) <= 3 && g.at({140, 60}).g < edge / 2);
            } else {
                assert(narrow < linked / 2);
                const int full = shot(Path::FullSpots, "full-spots");
                assert(std::abs(full - linked) <= 3);
            }
        }
        // Keep one history through closing and reopening a door in the source room.
        auto view = g.r3d.create_view(extent, {.samples = 1, .background = colors::black, .hdr = fog}).value_or({});
        assert(view);
        const auto door = [&](float z, int frames) {
            auto scene = room(fog, false, Path::Linked);
            scene.lights.cache_shadows = true;
            scene.fog.volumetric.history = .9f;
            assert(scene.draw(g.box, Mat4f::trs({9, 0, z}, {}, {.25f, 3, 3}), {.color = colors::black}));
            g.accumulate(view, scene, frames);
            return g.at({80, 60}).g;
        };
        const int open = door(3, 64);
        const int closed = door(0, fog ? 5 : 24);
        const int reopened = door(3, fog ? 6 : 24);
        std::cerr << (fog ? "fog" : "bounce") << " door " << open << ' ' << closed << ' ' << reopened << '\n';
        assert(open > 80 && closed < 20 && reopened > .8f * open);

        // Keep geometry fixed. A dim fill keeps fog history alive when the last
        // visible linked lamp disappears. Reuse the view as the link comes back.
        const auto moving = [&](Path path) {
            auto s = room(fog, true, path);
            s.lights.cache_shadows = true;
            s.fog.volumetric.history = .9f;
            if (fog)
                s.add_point_light({.position = {.5f, .5f, 2}, .color = {.0001f, .0001f, .0001f}, .radius = 2});
            return s;
        };
        auto history = g.r3d.create_view(extent, {.samples = 1, .background = colors::black, .hdr = fog}).value_or({});
        assert(history);
        const auto lit = moving(Path::Linked);
        g.accumulate(history, lit, 64);
        const int steady = g.at({80, 60}).g;
        assert(steady > 80);
        const auto check_return = [&](const Scene3D& away) {
            g.accumulate(history, away, fog ? 4 : 32);
            assert(g.at({80, 60}).g < 20);
            g.accumulate(history, lit, fog ? 6 : 32);
            assert(g.at({80, 60}).g > .8f * steady);
        };
        check_return(moving(Path::Unlinked));
        auto shifted = moving(Path::Linked);
        shifted.portals[0].entry.position.x = -6;
        check_return(shifted);
        auto moved = moving(Path::Linked);
        moved.lights.spots.front().position = {0, 0, 10};
        moved.lights.spots.front().direction = {0, 0, 1};
        check_return(moved);

        if (fog) {
            // Swap red for green at constant total brightness under a steady blue beam.
            auto overlap = moving(Path::Linked);
            auto& lamp = overlap.lights.spots.front();
            lamp.color = {48, 0, 0};
            overlap.add_point_light({.position = lamp.position, .color = {0, 0, 48}, .radius = 7, .volumetric = 2});
            g.accumulate(history, overlap, 32);
            const auto red = g.at({80, 60});
            assert(red.r > 100 && red.g < 10 && red.b > 100);
            lamp.color = {0, 48, 0};
            g.accumulate(history, overlap, 2);
            const auto green = g.at({80, 60});
            assert(green.r < 10 && std::abs(green.g - red.r) < 10 && std::abs(green.b - red.b) < 5);
        }
    }
    // Both doors are within both lamp radii. Only the first beam reaches the
    // measured wall. Keep its lamp at the boundary of the finer voxel window.
    const auto doors = [&](bool first, bool second) {
        auto scene = room(false, true, Path::Linked);
        auto& gi = scene.global_illumination;
        gi.area = {{-16, -4, -8}, {16, 4, 8}};
        gi.levels = 2;
        gi.side = 64;
        gi.probes.per_render = 128;
        auto other = scene.portals.front();
        other.exit.position.z = 5;
        other.entry.position.x = -11;
        scene.portals.push_back(other);
        auto light = scene.lights.spots.front();
        light.position.z = 5;
        scene.add_spot_light(light);
        const auto shutter = [&](float z, bool closed) {
            const Vec3f p{9, closed ? 0.f : 3.f, z};
            assert(scene.draw(g.box, Mat4f::trs(p, {}, {.25f, 2, 2}), {.color = colors::black}));
        };
        shutter(0, first);
        shutter(5, second);
        return scene;
    };
    const auto panel = [&] {
        int green = 0;
        for (int y = 57; y <= 63; ++y)
            for (int x = 77; x <= 83; ++x)
                green += g.at({f32(x), f32(y)}).g;
        return green / 49.f;
    };
    g.accumulate(doors(false, false), 160);
    const float steady = panel();
    auto view = g.r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
    assert(view && steady > 80);
    g.accumulate(view, doors(false, false), 128);
    g.accumulate(view, doors(false, true), 32);
    assert(g.r3d.debug_stats().gi_levels == 2 && std::abs(panel() - steady) < 1.f);
    g.accumulate(view, doors(true, false), 128);
    assert(panel() < 20);
    g.accumulate(view, doors(false, false), 64);
    assert(panel() > .8f * steady);

    // Two entries face the same wall. A shutter in the red room should leave
    // the blue bounce following the same sequence of probe updates as before.
    const auto overlap = [&](bool closed, bool fog = false) {
        auto scene = room(fog, true, Path::Linked);
        auto lamp = scene.lights.spots.front();
        scene.lights.spots.clear();
        scene.portals.clear();
        for (int side : {-1, 1}) {
            auto a = entry, b = exit;
            a.position.x = .8f * side;
            a.rotation = Quatf::axis_angle({0, 1, 0}, -22.f * side);
            a.size.x = 1.3f;
            b.position.z = 4.f * side;
            scene.portals.push_back({a, b});
            lamp.position.z = b.position.z;
            lamp.color = {side < 0 || fog ? 36.f : 0.f, 0, side > 0 ? 36.f : 0.f};
            scene.add_spot_light(lamp);
        }
        if (!fog)
            assert(scene.draw(g.box, Mat4f::trs({9, closed ? 0.f : 3.f, -4}, {}, {.125f, 2, 2}),
                              {.color = colors::black}));
        return scene;
    };
    const auto open = overlap(false);
    g.accumulate(open, 88);
    const auto control = g.at({80, 60});
    auto pair = g.r3d.create_view(extent, {.samples = 1, .background = colors::black}).value_or({});
    assert(pair && control.r > 60 && control.b > 60);
    g.accumulate(pair, open, 64);
    g.accumulate(pair, overlap(true), 24);
    const auto result = g.at({80, 60});
    assert(result.r < 20 && std::abs(result.b - control.b) < 3);

    // Both spots now contribute red in fog. Only the steady spot contributes
    // blue, so its blue level is also the reference red with the shutter closed.
    if (g.r3d.capabilities().local_shadows) {
        for (bool cached : {false, true}) {
            auto fog_view =
                g.r3d.create_view(extent, {.samples = 1, .background = colors::black, .hdr = true}).value_or({});
            assert(fog_view);
            auto scene = overlap(false, true);
            scene.lights.cache_shadows = cached;
            scene.fog.volumetric.history = .9f;
            scene.lod.enabled = false;
            // Enough opaque draws for a retained selection, away from the beam centre.
            for (int row = 0; row < 32; ++row) {
                std::array<MeshInstance3D, 8> boxes;
                for (int i = 0; i < 8; ++i)
                    boxes[i].transform = Mat4f::trs({8.2f, .02f * row - .3f, -3.7f + .02f * i}, {}, {.01f, .01f, .01f});
                assert(scene.draw_instanced(g.box, boxes, {.color = Color::rgb(10 + row, 0, 0)}));
            }
            std::array<MeshInstance3D, 1> door{};
            auto batch = InstanceBatch3D::create(g.box, {door.begin(), door.end()}).value_or({});
            assert(batch && scene.draw_instanced(batch, {.color = colors::black}));
            const auto shutter = [&](bool closed, int frames) {
                door[0].transform = Mat4f::trs({9, closed ? 0.f : 3.f, -4}, {}, {.125f, 2, 2});
                assert(batch.update(0, door));
                g.accumulate(fog_view, scene, frames);
                return g.at({80, 60});
            };
            // Admitting the fixed selection must not reset history in still fog.
            scene.debug.cache_local_shadow_gather = false;
            shutter(false, 8);
            const auto reference = g.pixels;
            scene.debug.cache_local_shadow_gather = true;
            fog_view = g.r3d.create_view(extent, {.samples = 1, .background = colors::black, .hdr = true}).value_or({});
            assert(fog_view);
            shutter(false, 8);
            assert(g.pixels == reference);
            const auto lit = shutter(false, 24);
            const auto& stats = g.r3d.debug_stats();
            if (stats.direct_retained_instances)
                assert(stats.local_gather_cached_copies >= 256);
            const auto blocked = shutter(true, 2);
            const auto back = shutter(false, 2);
            assert(lit.b > 80 && lit.r > lit.b + 30);
            assert(std::abs(blocked.b - lit.b) < 4 && std::abs(blocked.r - blocked.b) < 5);
            assert(std::abs(back.r - lit.r) < 5 && std::abs(back.b - lit.b) < 4);
            // Changing the fixed casters must invalidate the selection too.
            assert(scene.draw(g.box, Mat4f::trs({9, 0, -4}, {}, {.125f, 2, 2}), {.color = colors::black}));
            g.accumulate(fog_view, scene, 2);
            assert(std::abs(g.at({80, 60}).r - blocked.r) < 5);

            // Put both lamps behind the open entry. The weaker one leaves and
            // returns, including a run with streamed geometry and no shadow maps.
            scene.debug.retain_scene_instances = cached;
            auto& lamp = scene.lights.spots.front();
            lamp.position = scene.lights.spots.back().position;
            lamp.color.r = 9;
            for (auto& spot : scene.lights.spots)
                spot.shadow_enabled = cached;
            g.accumulate(fog_view, scene, 24);
            const auto weak = g.at({80, 60});
            assert(weak.r > weak.b + 10);
            lamp.position.y = 10;
            g.accumulate(fog_view, scene, 1);
            const auto gone = g.at({80, 60});
            assert(std::abs(gone.b - weak.b) < 4 && std::abs(gone.r - gone.b) < 4);
            lamp.position.y = 0;
            g.accumulate(fog_view, scene, 1);
            const auto returned = g.at({80, 60});
            assert(std::abs(returned.r - weak.r) < 4 && std::abs(returned.b - weak.b) < 4);
        }

        // Compare the first frame of a move with the same pose after the fog has settled.
        for (bool maps : {false, true}) {
            auto scene = overlap(false, true);
            scene.fog.volumetric.history = .9f;
            auto fog_view =
                g.r3d.create_view(extent, {.samples = 1, .background = colors::black, .hdr = true}).value_or({});
            assert(fog_view);
            const auto centre = [&](int frames) {
                g.accumulate(fog_view, scene, frames);
                return g.at({80, 60});
            };
            // Turning a spot leaves its position fixed, and the blue beam stays steady.
            for (auto& spot : scene.lights.spots)
                spot.shadow_enabled = maps;
            const auto straight = centre(32);
            scene.lights.spots.front().direction = Quatf::axis_angle({0, 0, 1}, -9).rotate({-1, 0, 0});
            const auto turned = centre(1);
            const auto aimed = centre(48);
            assert(straight.r > aimed.r + 5 && std::abs(turned.r - aimed.r) <= 1);
            assert(std::abs(turned.b - straight.b) <= 1);

            // Slow down, reverse and revisit the same pose. Compare the
            // moving red beam to settled fog under the steady blue beam.
            const auto turn = [&](f32 angle, int frames) {
                scene.lights.spots.front().direction = Quatf::axis_angle({0, 0, 1}, -angle).rotate({-1, 0, 0});
                centre(frames);
                f32 red = 0;
                for (int y = 57; y <= 63; ++y)
                    for (int x = 77; x <= 83; ++x)
                        red += g.at({f32(x), f32(y)}).r;
                return red / 49.f;
            };
            const f32 settled_red = turn(16.f, 48);
            for (int step = -12; step <= 1; ++step) {
                const f32 angle = 10.5f + 5.5f * std::cos(step * pi_v / 48.f);
                const f32 red = turn(angle, step == -12 ? 24 : 1);
                if (std::abs(step) <= 1)
                    assert(std::abs(red - settled_red) < 1.f);
            }

            // The red point light still reaches the centre after moving.
            for (const auto& spot : scene.lights.spots)
                scene.add_point_light({.position = spot.position,
                                       .color = spot.color,
                                       .radius = spot.radius,
                                       .volumetric = spot.volumetric,
                                       .shadow_enabled = maps});
            scene.lights.spots.clear();
            const auto sample = [&](f32 y, int frames) {
                scene.lights.points.front().position.y = y;
                return centre(frames);
            };
            const auto start = sample(0, 32);
            for (f32 y : {1.8f, 1.2f}) {
                const auto moved = sample(y, 1);
                const auto settled = sample(y, 48);
                const auto back = sample(0, 1);
                assert(start.r > settled.r + 3 && settled.r > settled.b + 20);
                assert(std::abs(moved.r - settled.r) <= 1 && std::abs(back.r - start.r) <= 1);
                assert(std::abs(moved.b - start.b) <= 1 && std::abs(back.b - start.b) <= 1);
            }

            // Both point lights use one opening and exchange places. Reverse
            // submission order too, so only the source IDs follow their motion.
            auto& points = scene.lights.points;
            points[0].id = 1;
            points[1].id = 2;
            points[0].position = {10, 1.15f, 4};
            points[1].position.y = 1.65f;
            points[1].color.r = 9;
            const auto apart = centre(48);
            std::swap(points[0].position, points[1].position);
            std::swap(points[0], points[1]);
            const auto crossed = centre(1);
            const auto rest = centre(48);
            assert(apart.r > rest.r + 5 && rest.b > apart.b + 10);
            assert(std::abs(crossed.r - rest.r) <= 2 && std::abs(crossed.b - rest.b) <= 2);
        }
    }
    std::cout << "planar: local lamps through portals in fog and GI\n";
}

// No GI or ambient light: a roof blocks ordinary sunlight on the floor. The rotated portal supplies a different
// solar direction from a source opening outside the camera. Its shadow must stop at each opening's plane.
void test_portal_sun(Gpu& g) {
    const auto run = [&](std::string_view name, bool linked, int blocker, float shift = 0) {
        Scene3D scene;
        scene.camera = Camera3D::look_at({0, 2.5f, 6}, {0, 0, 1.5f});
        scene.lights.ambient = {0, 0, 0};
        scene.lights.sun = {.direction = {1, 1, 0}, .color = {.8f, .7f, .6f}};
        scene.lights.shadow_area = {{-6, -1, -4}, {15, 8, 8}};
        scene.lights.shadow_resolution = 256;
        scene.lights.shadow_cascades = 4;
        scene.lights.cache_shadows = true;
        const Material3D black{.color = colors::black};
        assert(scene.draw(g.floor, {}, {.color = colors::white}));
        assert(scene.draw(g.box, Mat4f::trs({0, 3.5f, 2}, {}, {13, .25f, 10}), black));
        if (linked)
            scene.portals.push_back(
                {{{shift, 1.5f, 0}, {}, {2, 3}}, {{8, 1.5f, 0}, Quatf::axis_angle({0, 1, 0}, 90), {2, 3}}});
        if (blocker == 1)
            assert(scene.draw(g.box, Mat4f::trs({9, 3, 0}, {}, {.25f, 4, 3}), black));
        if (blocker == 2)
            assert(scene.draw(g.box, Mat4f::trs({0, .8f, 1.2f}, {}, {3, .25f, .4f}), black));
        if (blocker == 3)
            assert(scene.draw(g.box, Mat4f::trs({7, 1, 0}, {}, {.25f, 2, 3}), black));
        if (blocker == 4)
            assert(scene.draw(g.box, Mat4f::trs({0, 3, -1}, {}, {3, 3, .25f}), black));
        if (blocker >= 7) {
            scene.portals.push_back({{{9, 3, 0}, Quatf::axis_angle({0, 1, 0}, -90), {3, 4}},
                                     {{12, 2, 0}, Quatf::axis_angle({0, 1, 0}, 90), {3, 4}}});
            if (blocker == 8)
                assert(scene.draw(g.box, Mat4f::trs({8.5f, 2.5f, 0}, {}, {.2f, 3, 3}), black));
            if (blocker == 9)
                assert(scene.draw(g.box, Mat4f::trs({13, 3, 0}, {}, {.25f, 4, 3}), black));
            if (blocker == 10)
                assert(scene.draw(g.box, Mat4f::trs({0, .8f, 1.2f}, {}, {3, .25f, .4f}), black));
        }
        if (blocker == 5 || blocker == 6) {
            const PortalPose3D obstacle = blocker == 5
                                              ? PortalPose3D{{9, 3, 0}, Quatf::axis_angle({0, 1, 0}, 90), {3, 4}}
                                              : PortalPose3D{{0, .8f, 1.2f}, {}, {3, 2}};
            scene.portals.push_back({obstacle, {{40, 2, 0}, Quatf::axis_angle({0, 1, 0}, -90), {3, 4}}});
        }
        g.frame(scene);
        const Rgb first = g.at(scene.camera, {shift, 0, 2});
        g.frame(scene); // cached ordinary maps and the two new clipped passes must agree on the next frame
        if (linked)
            assert(g.r3d.debug_stats().local_shadow_cached >= 2);
        const Rgb inside = g.at(scene.camera, {shift, 0, 2});
        const Rgb outside = g.at(scene.camera, {shift + 1.5f, 0, 2});
        const Rgb past = g.at(scene.camera, {shift, 0, 4});
        std::cerr << name << ": " << inside.r << ',' << inside.g << ',' << inside.b << " outside=" << outside.r
                  << " past=" << past.r << '\n';
        g.capture(name);
        assert(std::abs(first.r - inside.r) <= 2);
        assert(outside.r < 25 && past.r < 25);
        return inside;
    };
    const Rgb closed = run("sun-unlinked", false, 0);
    const Rgb open = run("sun-linked", true, 0);
    const Rgb source = run("sun-source-blocked", true, 1);
    const Rgb target = run("sun-target-blocked", true, 2);
    const Rgb source_behind = run("sun-source-behind", true, 3);
    const Rgb target_behind = run("sun-target-behind", true, 4);
    const Rgb moved = run("sun-moved", true, 0, .75f);
    const Rgb source_portal = run("sun-source-next-portal", true, 5);
    const Rgb target_portal = run("sun-target-next-portal", true, 6);
    assert(closed.r < 25 && open.r > 100);
    assert(source.r < 25 && target.r < 25);
    assert(std::abs(source_behind.r - open.r) <= 8 && std::abs(target_behind.r - open.r) <= 8);
    assert(std::abs(moved.r - open.r) <= 8);
    assert(source_portal.r < 25 && target_portal.r < 25);
    assert(std::abs(run("sun-two-links", true, 7).r - open.r) <= 8);
    assert(run("sun-middle-blocked", true, 8).r < 25);
    assert(run("sun-final-blocked", true, 9).r < 25);
    assert(run("sun-first-blocked", true, 10).r < 25);
    const auto bounce = [&](bool gi, bool blocked, float strip_z = 0) {
        Scene3D scene;
        scene.camera = Camera3D::look_at({0, 1.5f, 3}, {0, 1.5f, 4});
        scene.lights.ambient = {0, 0, 0};
        scene.lights.sun = {.direction = {1, 1, 0}, .color = {2, 2, 2}};
        scene.lights.shadow_area = {{-6, -1, -4}, {15, 8, 8}};
        scene.lights.shadow_resolution = 256;
        scene.global_illumination = {
            .enabled = gi, .area = {{-4, -1, -4}, {14, 6, 8}}, .cell = .25f, .levels = 1, .side = 96, .height = 32};
        scene.global_illumination.probes.per_render = 2048;
        scene.global_illumination.probes.rays = 128;
        const Material3D black{.color = colors::black};
        // The beam climbs one metre per metre toward the opening at z = 0.
        // At y = .04 it reaches z = 2.96. Put the strip within a single row of .25 m voxels.
        const auto floor = strip_z == 0 ? Mat4f{} : Mat4f::trs({0, .04f, strip_z}, {}, {.09f, 1, .008f});
        assert(scene.draw(g.floor, floor, {.color = colors::white}));
        assert(scene.draw(g.box, Mat4f::trs({0, 3.5f, 2}, {}, {13, .25f, 10}), black));
        assert(scene.draw(g.box, Mat4f::trs({4, 3, 0}, {}, {.25f, 8, 20}), black));
        assert(scene.draw(g.box, Mat4f::trs({0, 1.5f, 4}, {}, {3, 3, .25f}), {.color = colors::white}));
        scene.portals.push_back({{{0, 1.5f, 0}, {}, {2, 3}}, {{8, 1.5f, 0}, Quatf::axis_angle({0, 1, 0}, 90), {2, 3}}});
        if (blocked)
            assert(scene.draw(g.box, Mat4f::trs({9, 3, 0}, {}, {.25f, 4, 3}), black));
        for (int frame = 0; frame < (gi ? 128 : 2); ++frame)
            g.frame(scene);
        const Rgb value = g.at({80, 60});
        const char* name = !gi ? "sun-bounce-no-gi" : blocked ? "sun-bounce-blocked" : "sun-bounce-gi";
        if (strip_z != 0)
            name = strip_z < 3 ? "sun-bounce-inside" : "sun-bounce-outside";
        g.capture(name);
        std::cerr << name << ": " << value.r << ',' << value.g << ',' << value.b << '\n';
        return value;
    };
    const Rgb no_bounce = bounce(false, false), indirect = bounce(true, false), blocked_bounce = bounce(true, true);
    assert(no_bounce.r < 25 && indirect.r > no_bounce.r + 20);
    assert(blocked_bounce.r + 15 < indirect.r);
    const Rgb inside = bounce(true, false, 2.875f), outside = bounce(true, false, 3.125f);
    assert(outside.r < 25 && inside.r > outside.r + 15);
    std::cout << "planar: direct sun through portal\n";
}

#if KIN_ENABLE_PHYSICS3D
// A black partition separates two places. Only the linked aperture connects a white receiver to the green emitter
// in the other place. A blocker on either segment must stop that light; reducing the opening must reduce it too.
void test_portal_gi(Gpu& g) {
    const auto run = [&](std::string_view name, bool linked, int blocker, f32 opening, bool front = true,
                         GiEmitters3D emitters = GiEmitters3D::Exact) {
        Scene3D scene;
        scene.camera = Camera3D::look_at({0, 1.5f, 1}, {0, 1.5f, 3});
        scene.lights.sun.color = scene.lights.ambient = {0, 0, 0};
        scene.global_illumination = {
            .enabled = true, .area = {{-4, -1, -4}, {12, 5, 5}}, .cell = 0.25f, .levels = 1, .side = 64, .height = 32};
        scene.global_illumination.probes.per_render = 2048;
        scene.global_illumination.probes.rays = 128;
        scene.global_illumination.emitters = emitters;
        const Material3D black{.color = colors::black};
        const Material3D green{.color = Color::rgb(10, 255, 10), .emissive = 2};
        assert(scene.draw(g.box, Mat4f::trs({4, 1.5f, 0}, {}, {0.5f, 8, 14}), black));
        assert(scene.draw(g.box, Mat4f::trs({0, 1.5f, 3}, {}, {3, 3, 0.25f}), {.color = colors::white}));
        assert(scene.draw(g.box, Mat4f::trs({8, 1.5f, 3}, {}, {4, 4, 0.25f}), green));
        if (blocker)
            assert(scene.draw(g.box, Mat4f::trs({blocker == 1 ? 0.0f : 8.0f, 1.5f, 0.75f}, {}, {5, 5, 0.25f}), black));
        kin::EcsWorld world;
        auto exit = world.raw().entity();
        exit.set<WorldTransform3D>({Mat4f::translation({8, 1.5f, 0})});
        exit.set<Portal3D>({.enabled = false, .size = {opening, opening}});
        auto entry = world.raw().entity();
        entry.set<WorldTransform3D>(
            {Mat4f::trs({0, 1.5f, 0}, front ? Quatf{} : Quatf::axis_angle({0, 1, 0}, 180), {1, 1, 1})});
        entry.set<Portal3D>({.enabled = linked, .size = {3, 3}, .exit = {exit.id()}});
        PlanarViews3D planar{g.r3d};
        assert(planar.render(world, scene, extent));
        assert(scene.portals.size() == (linked ? 1u : 0u));
        assert(planar.views_rendered() == 0); // lighting crosses an off-screen portal without needing its picture
        g.accumulate(scene, 128);
        const Rgb value = g.at({80, 60});
        g.capture(name);
        std::cerr << "portal GI " << name << ": " << value.r << ',' << value.g << ',' << value.b << '\n';
        return value;
    };
    const Rgb closed = run("gi-unlinked", false, 0, 3);
    const Rgb open = run("gi-linked", true, 0, 3);
    const Rgb entry = run("gi-entry-blocked", true, 1, 3);
    const Rgb exit = run("gi-exit-blocked", true, 2, 3);
    const Rgb narrow = run("gi-narrow", true, 0, 0.25f);
    const Rgb back = run("gi-back-facing", true, 0, 3, false);
    const Rgb probes = run("gi-probes", true, 0, 3, true, GiEmitters3D::Probes);
    assert(open.g > closed.g + 25 && open.g > open.r + 20);
    assert(entry.g < open.g / 3 && exit.g < open.g / 3);
    assert(narrow.g < open.g / 2);
    assert(back.g < open.g / 3);
    assert(std::abs(probes.g - open.g) <= 4); // the portal's emitter path is counted once with either strategy
    std::cout << "planar: GI through portals\n";
}
#endif

} // namespace

int main() {
    test_plane_through();
    test_mirror_view();
    test_portal_view();
    test_params();
    test_crossing_and_rays();
    test_chain();
    test_on_screen();
    test_surface_transform();
    test_window();
    std::cout << "planar: camera arithmetic\n";

    App app;
    auto& window = app.create_window({.title = "planar views", .width = 160, .height = 120, .hidden = true});
    Renderer2D r{make_render_backend(window, false, true)};
    Renderer3D r3d{r};
    const bool require = std::getenv("KIN_REQUIRE_GPU_TESTS") != nullptr;
    if (!r3d.available() || !shader_compiler_available())
        return require ? 1 : 77;
    const std::filesystem::path shaders{KIN_ENGINE_SHADERS};
    const SurfaceShader3D reflection =
        r3d.compile_surface_shader(shaders / "planar_reflection.surface.glsl").value_or({});
    const SurfaceShader3D portal = r3d.compile_surface_shader(shaders / "planar_window.surface.glsl").value_or({});
    if (!reflection || !portal)
        return require ? 1 : 77;
    Gpu g{r, r3d};
    assert(g.main && g.other && g.box && g.floor && g.quad);
    test_clip_plane(g);
    test_draw_clip(g);
    test_draw_again(g);
    test_render_part(g);
    test_render_part_features(g);
    test_clusters_and_clip(g);
    test_mirror(g, reflection);
    test_portal(g, portal);
#if KIN_ENABLE_PHYSICS3D
    test_portal_crossing_picture(g, {reflection, portal});
    test_mirror_through_portal(g, {reflection, portal});
#endif
    test_portal_sun(g);
    test_portal_lamps(g);
    test_portal_lamp_transport(g);
#if KIN_ENABLE_PHYSICS3D
    test_portal_gi(g);
#endif
}
