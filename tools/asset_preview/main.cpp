#include "asset_preview_shader.hpp"
#include "character.hpp"
#include "options.hpp"

#include <cstdio>
#include <iostream>
#include <kin/assets/content.hpp>
#include <kin/assets/file_watcher.hpp>
#include <kin/core/json.hpp>
#include <kin/render3d/assets3d.hpp>
#include <kin/render3d/diagnostics3d.hpp>
#include <kin/render3d/renderer3d.hpp>
#include <kin/runtime/run_report.hpp>
#include <kin/runtime/scene_app.hpp>
#include <kin/ui2/context.hpp>
#include <memory>
#include <stdexcept>

namespace kin::asset_preview {
namespace {
class Preview final : public Scene {
    Options _options;
    FileWatcher& _files;
    std::vector<u32> _watches;
    bool _model_changed = false, _animator_changed = false, _materials_changed = false;
    std::unique_ptr<Character> _character;
    std::unique_ptr<Renderer3D> _renderer;
    std::unique_ptr<Assets3D> _assets;
    std::shared_ptr<const Model3D> _model;
    std::shared_ptr<const MaterialBinding3D> _binding;
    std::filesystem::path _sidecar;
    std::vector<Material3D> _materials;
    std::vector<Pose3D> _poses;
    std::vector<std::vector<Mat4f>> _joints;
    MaterialShader3D _inspect;
    View3D _view;
    Scene3D _scene;
    Mesh3D _box;
    ui2::Context _ui;
    Vec3f _offset{};
    float _radius = 1, _zoom = 1, _elapsed = 0;
    bool _frozen = false;
    bool _diagnostics_active = false;
    int _material_mode = -1, _reloads = 0;
    std::string _error;
    Vec2i pixels(Renderer2D& r) const {
        auto native = r.scoped_native_coordinates();
        return r.output_size();
    }
    void watch_files() {
        for (const u32 id : _watches)
            _files.unwatch(id);
        _watches.clear();
        if (_character || _options.watch)
            for (const auto& file : _model->source_files)
                _watches.push_back(_files.watch(file, [this](const auto&) { _model_changed = true; }));
        if (_character)
            for (const auto& file : _character->files())
                _watches.push_back(_files.watch(file, [this](const auto&) { _animator_changed = true; }));
        if (_options.watch && _binding)
            for (const auto& file : _binding->source_files)
                _watches.push_back(_files.watch(file, [this](const auto& path) {
                    _assets->invalidate(path);
                    _materials_changed = true;
                }));
    }
    std::unique_ptr<Character> make_character(std::shared_ptr<const Model3D> model) const {
        if (_options.animator.empty())
            return nullptr;
        auto character = std::make_unique<Character>(_options.root, _options.animator, std::move(model), _options.clip);
        if (_character) {
            character->go_on_from(*_character);
            return character;
        }
        character->turn = _options.turn;
        for (const auto& [name, value] : _options.parameters)
            character->set(name, value);
        return character;
    }
    // Only the animator, or a file it names, changed.
    void reload_character() {
        try {
            _character = make_character(_model);
            _error.clear();
            ++_reloads;
            watch_files();
        } catch (const std::exception& error) {
            _error = error.what();
            std::cerr << "Asset preview reload: " << _error << '\n';
        }
    }
    std::shared_ptr<const Model3D> preview_model() {
        if (!_options.shape.empty()) {
            if (_model)
                return _model;
            auto data = _options.shape == "cube"    ? meshes::box({2, 2, 2})
                        : _options.shape == "plane" ? meshes::plane({2, 2}, 32)
                                                    : meshes::sphere(1, 96, 48);
            if (!generate_tangents(data))
                throw std::runtime_error("cannot generate preview tangents");
            auto mesh = _renderer->create_mesh(data);
            if (!mesh)
                throw std::runtime_error(diagnostics3d_text(mesh.diagnostics));
            auto model = std::make_shared<Model3D>();
            model->parts.push_back({.name = _options.shape, .mesh = *mesh});
            model->bounds = mesh->bounds();
            return model;
        }
        const auto size = content_file_size(_options.root / _options.model);
        if (!size || *size > 32u * 1024u * 1024u)
            throw std::runtime_error("model missing or exceeds the preview's 32 MiB source limit");
        auto model = _assets->load_model(_options.model).value_or({});
        if (!model)
            throw std::runtime_error(diagnostics3d_text(_assets->diagnostics()));
        return model.shared();
    }
    bool reload(bool full = true) {
        try {
            if (full)
                _assets->clear(); // old handles remain live until the candidate is valid
            auto candidate = preview_model();
            if (candidate->parts.size() > 256 || candidate->skeletons.size() > 16)
                throw std::runtime_error("preview supports at most 256 parts and 16 skeletons");
            const auto bounds = candidate->bounds;
            const float radius = _options.shape == "sphere" ? bounds.size().x * .5f : bounds.radius();
            if (!std::isfinite(radius) || radius < 1e-6f || radius > 100000)
                throw std::runtime_error("model needs finite, nondegenerate bounds");
            if (_options.part >= int(candidate->parts.size()))
                throw std::runtime_error("selected part is outside the model");
            if (_options.animator.empty() && !_options.clip.empty() &&
                !std::any_of(candidate->clips.begin(), candidate->clips.end(),
                             [&](const auto& clip) { return clip.name == _options.clip; }))
                throw std::runtime_error("animation clip not found: " + _options.clip);
            auto sidecar = _options.materials;
            if (sidecar.empty()) {
                sidecar = _options.model;
                sidecar.replace_extension(".kinmaterials");
                const auto full = sidecar.is_absolute() ? sidecar : _options.root / sidecar;
                if (!content_file_exists(full))
                    sidecar.clear();
            }
            std::shared_ptr<const MaterialBinding3D> binding;
            if (!sidecar.empty()) {
                auto loaded = _assets->load_materials(sidecar, candidate, _options.variant).value_or({});
                if (!loaded)
                    throw std::runtime_error(diagnostics3d_text(_assets->diagnostics()));
                binding = loaded.shared();
            } else if (!_options.variant.empty())
                throw std::runtime_error("a material variant requires a .kinmaterials sidecar");
            std::vector<Pose3D> poses;
            std::vector<std::vector<Mat4f>> joints;
            for (const auto& skeleton : candidate->skeletons) {
                poses.push_back(skeleton.rest_pose());
                joints.emplace_back();
                compute_joint_matrices(skeleton, poses.back(), joints.back());
            }
            auto character = make_character(candidate);
            // Commit only after all import, binding and pose checks succeed.
            _character = std::move(character);
            _model = std::move(candidate);
            _binding = std::move(binding);
            _sidecar = std::move(sidecar);
            _poses = std::move(poses);
            _joints = std::move(joints);
            _radius = radius;
            const auto centre = bounds.center();
            _offset = {-centre.x, -bounds.min.y, -centre.z};
            _material_mode = -1;
            _error.clear();
            ++_reloads;
            _view.reset_history();
            watch_files();
            return true;
        } catch (const std::exception& error) {
            _error = error.what();
            std::cerr << "Asset preview reload: " << _error << '\n';
            return false;
        }
    }
    void prepare_materials() {
        if (_material_mode == _options.mode)
            return;
        _materials.clear();
        _materials.reserve(_model->parts.size());
        for (size_t i = 0; i < _model->parts.size(); ++i) {
            auto material = _binding ? _binding->materials[i] : _model->parts[i].material;
            if (_options.mode == 7) {
                material = Material3D{
                    .color = Color::rgb(160, 230, 215), .unlit = true, .casts_shadow = false, .wireframe = true};
            } else if (_options.mode) {
                if (!_inspect)
                    throw std::runtime_error("inspection shader unavailable; rebuild with glslc");
                material.shader = _inspect;
                material.surface = {};
                material.shader_params.fill(0);
                material.shader_params[0] = float(_options.mode);
                if (_options.mode != 1)
                    material.blend = material.blend == Blend3D::Mask ? Blend3D::Mask : Blend3D::Opaque;
                material.casts_shadow = false;
            }
            _materials.push_back(std::move(material));
        }
        _material_mode = _options.mode;
    }
    // The joints over the picture, whatever is in front of them, and the name of the one under the pointer.
    void draw_skeletons(Renderer2D& renderer, const Mat4f& placement) {
        const auto size = renderer.output_size();
        const Rectf area{0, 0, float(size.x), float(size.y)};
        const Vec2f pointer = _ui.pointer();
        const std::string* named = nullptr;
        Vec2f at{};
        float nearest = 12;
        for (size_t i = 0; i < _model->skeletons.size(); ++i) {
            const auto& skeleton = _model->skeletons[i];
            compute_world_matrices(skeleton, _poses[i], _joint_places);
            const auto shown = [&](size_t joint) {
                return _scene.camera.project((placement * _joint_places[joint]).apply({}), area);
            };
            for (size_t j = 0; j < skeleton.parents.size(); ++j) {
                const auto here = shown(j);
                if (!here)
                    continue;
                if (const i32 parent = skeleton.parents[j]; parent >= 0)
                    if (const auto from = shown(size_t(parent)))
                        renderer.draw_line(from->pos, here->pos, Color::rgba(255, 205, 90, 230), 2);
                renderer.fill_circle(here->pos, 2.5f, Color::rgb(255, 240, 205));
                if (const float away = std::hypot(here->pos.x - pointer.x, here->pos.y - pointer.y); away < nearest) {
                    nearest = away;
                    named = &skeleton.names[j];
                    at = here->pos;
                }
            }
        }
        if (!named)
            return;
        const auto style = words();
        const float wide = ui2::measure_text(style.font, *named, style.scale).x;
        ui2::Panel back{.bounds = {at.x + 10, at.y - 11, wide + 16, 22}, .color = Color::rgba(15, 20, 28, 235)};
        ui2::run(_ui, back);
        ui2::Label name{.bounds = {at.x + 18, at.y - 10, wide, 20}, .text = *named, .text_style = style};
        ui2::run(_ui, name);
    }
    // What is wrong with the files on disk, whole, whatever else is shown.
    void show_error(Vec2f size) {
        if (_error.empty())
            return;
        ui2::WrappedText text{.text = _error, .text_style = words(Color::rgb(255, 160, 120))};
        const float wide = size.x - 36;
        const ui2::TextWrapOptions lines{
            .max_width = wide, .scale = text.text_style.scale, .line_spacing = text.line_spacing};
        const float high = ui2::measure_wrapped_text(text.text_style.font, _error, lines).y;
        ui2::Panel back{.bounds = {8, size.y - high - 28, size.x - 16, high + 20},
                        .color = Color::rgba(15, 20, 28, 235)};
        ui2::run(_ui, back);
        text.bounds = {18, size.y - high - 18, wide, high};
        ui2::run(_ui, text);
    }
    void hud(Renderer2D& renderer) {
        if (!_options.hud)
            return;
        const auto size = renderer.output_size();
        const auto& stats = _renderer->stats();
        const bool panel = _character && _options.panel;
        const float width = std::min(700.f, float(size.x) - 16 - (panel ? Character::width + 8 : 0));
        ui2::Panel back{.bounds = {8, 8, width, 112}, .color = Color::rgba(15, 20, 28, 225)};
        ui2::run(_ui, back);
        const auto label = [&](float y, std::string text, Color color = colors::white) {
            ui2::Label item{.bounds = {18, y, width - 20, 20},
                            .text = std::move(text),
                            .text_style = words(color),
                            .overflow = ui2::TextOverflow::Ellipsis};
            ui2::run(_ui, item);
        };
        auto title = _options.shape.empty() ? _options.model.filename().string()
                                            : _options.materials.filename().string() + " / " + _options.shape;
        if (!_options.variant.empty())
            title += " / " + _options.variant;
        label(12, title + "   " + std::string(modes[_options.mode]) + "   " + (_frozen ? "frozen" : "live") +
                      "   F1 stats");
        label(33, "RMB orbit / MMB pan / wheel zoom / HOME frame / TAB mode / . part");
        label(54, "R reload / B bounds / G floor / S sun / A AO / O ortho / K joints / SPACE freeze / RIGHT step");
        char line[160];
        std::snprintf(line, sizeof(line), "%u draws / %llu triangles / CPU record %.3f ms / feature targets %.2f MiB",
                      stats.draws, static_cast<unsigned long long>(stats.triangles), stats.cpu_ms,
                      double(stats.feature_bytes) / (1024 * 1024));
        label(75, line, Color::rgb(155, 225, 205));
        const auto dimensions = _model->bounds.size();
        std::snprintf(line, sizeof(line), "Authored units: %.3g x %.3g x %.3g / %zu parts / part %d / H hide HUD",
                      dimensions.x, dimensions.y, dimensions.z, _model->parts.size(), _options.part);
        label(96, line, Color::rgb(175, 185, 205));
    }
    // One step of the clock everything moves by.
    void advance(float dt) {
        _elapsed += dt;
        if (_character)
            _character->step(dt);
    }
    Vec3f _pan{};
    std::vector<Mat4f> _joint_places;

public:
    Preview(Options options, FileWatcher& files) : _options(std::move(options)), _files(files) {}
    std::string_view name() const override { return "Asset preview"; }
    void on_enter(SceneContext& ctx) override {
        _renderer = std::make_unique<Renderer3D>(ctx.renderer);
        if (!_renderer->available())
            throw std::runtime_error("asset preview requires the GPU backend");
        _assets = std::make_unique<Assets3D>(
            *_renderer, _options.root, Assets3D::Limits{.models = 2, .textures = 128, .materials = 16, .shaders = 16});
        _view = _renderer->create_view(pixels(ctx.renderer), {.samples = 2}).value_or({});
        if (!_view)
            throw std::runtime_error("preview render target could not be created");
        const auto shader = asset_preview_shader("inspect.frag.spv");
        if (!shader.empty())
            _inspect = _renderer->create_material_shader(shader).value_or({});
        _box = _renderer->create_mesh(meshes::box({1, 1, 1})).value_or({});
        if (!reload())
            throw std::runtime_error(_error);
        if (_character)
            for (float time = 0; time < _options.time; time += 1.f / 60)
                _character->step(1.f / 60);
        if (_options.inspect) {
            JsonWriter json(std::cout);
            json.begin_object();
            write_report(json);
            json.end_object();
            std::cout << '\n';
        }
    }
    void on_exit(SceneContext&) override {
        for (const u32 id : _watches)
            _files.unwatch(id);
        _character.reset();
        _scene.clear();
        _materials.clear();
        _binding.reset();
        _model.reset();
        _view = {};
        _box = {};
        _inspect = {};
        _assets.reset();
        _renderer.reset();
    }
    void collect_actions(InputActionContext& actions) const override {
        for (const auto* action : {"mode", "bounds", "ground", "shadows", "ao", "projection", "freeze", "reload",
                                   "home", "part", "hud", "skeleton", "step", "quit"})
            actions.add("preview." + std::string(action), action);
        for (int i = 1; _character && i <= max_action_keys; ++i)
            actions.add("preview.action" + std::to_string(i), "play action " + std::to_string(i));
    }
    void update(SceneContext& ctx) override {
        const auto pressed = [&](const char* name) { return ctx.input.pressed("preview." + std::string(name)); };
        if (pressed("quit"))
            ctx.app.quit();
        if (pressed("mode"))
            _options.mode = (_options.mode + 1) % int(std::size(modes));
        if (pressed("bounds"))
            _options.bounds = !_options.bounds;
        if (pressed("ground"))
            _options.ground = !_options.ground;
        if (pressed("shadows"))
            _options.shadows = !_options.shadows;
        if (pressed("ao"))
            _options.ao = !_options.ao;
        if (pressed("projection")) {
            _options.orthographic = !_options.orthographic;
            _view.reset_history();
        }
        if (pressed("freeze"))
            _frozen = !_frozen;
        if (pressed("hud"))
            _options.hud = !_options.hud;
        if (pressed("skeleton"))
            _options.skeleton = !_options.skeleton;
        if (pressed("part"))
            _options.part = (_options.part + 2) % int(_model->parts.size() + 1) - 1;
        if (pressed("home")) {
            _zoom = 1;
            _pan = {};
            _options.yaw = 35;
            _options.pitch = 25;
            _elapsed = 0;
        }
        if (_options.watch)
            _files.poll(); // The driven preview server does not run the windowed asset pump.
        if (pressed("reload") || _model_changed)
            reload();
        else if (_materials_changed)
            reload(false);
        else if (_animator_changed)
            reload_character();
        _model_changed = _animator_changed = _materials_changed = false;
        for (int i = 0; _character && i < max_action_keys; ++i)
            if (pressed(("action" + std::to_string(i + 1)).c_str()))
                _character->play_action(size_t(i));
        if (pressed("step")) {
            _frozen = true;
            advance(ctx.dt);
        } else if (!_frozen)
            advance(ctx.dt);
    }
    void render(SceneContext& ctx) override {
        auto& renderer = ctx.renderer;
        renderer.clear(Color::rgb(24, 29, 38));
        const auto size = pixels(renderer);
        if (size.x < 1 || size.y < 1)
            return;
        if (size != _view.size() && !_renderer->resize(_view, size))
            throw std::runtime_error("preview resize failed");
        if (!_frozen || _character) { // (a step of a transition is looked at from all sides)
            const auto delta = ctx.input.frame_mouse_motion();
            if (ctx.input.mouse_held(MouseButton::Right)) {
                _options.yaw -= delta.x * .3f;
                _options.pitch = std::clamp(_options.pitch + delta.y * .3f, -85.f, 85.f);
            }
            if (ctx.input.mouse_held(MouseButton::Middle))
                _pan += (_scene.camera.right() * (-delta.x) + _scene.camera.up() * delta.y) * (_radius * _zoom * .002f);
            _zoom = std::clamp(_zoom * std::exp(-ctx.input.frame_mouse_wheel_y() * .12f), .15f, 20.f);
        }
        prepare_materials();
        _scene.clear();
        _scene.time = _options.time + _elapsed;
        const float fit = 1 / std::min(1.f, float(size.x) / size.y);
        // A character stands on the floor as it does in a game, and is followed as it goes; anything else is put on it.
        const Vec3f origin = _character ? _character->position() : _offset;
        const Vec3f floor = _character ? origin : Vec3f{};
        const Vec3f target = origin + _model->bounds.center() + _pan;
        _scene.camera = Camera3D::orbit(target, _options.yaw + _elapsed * _options.turntable, _options.pitch,
                                        _radius * 3.2f * _zoom * fit, 45);
        _scene.camera.z_near = std::max(_radius * .001f, 1e-6f);
        _scene.camera.z_far = std::max(_radius * 100, length(_scene.camera.position) + _radius * 10);
        if (_options.orthographic) {
            _scene.camera.projection = Projection3D::Orthographic;
            _scene.camera.height = _radius * 2.5f * _zoom * fit;
        }
        _scene.lights.sun.direction = {-.4f, 1, .5f};
        _scene.lights.sun.color = {1.1f, 1.05f, 1};
        _scene.lights.ambient = {.3f, .35f, .42f};
        _scene.lights.shadow_resolution = 2048;
        _scene.lights.shadow_cascades = 1;
        _scene.lights.shadow_area = {floor + Vec3f{-_radius * 2, -_radius * .05f, -_radius * 2},
                                     floor + Vec3f{_radius * 2, _radius * 2.5f, _radius * 2}};
        if (!_options.shadows || _options.mode != 0)
            _scene.lights.shadow_area = {};
        _scene.ambient_occlusion.enabled = _options.ao && _options.mode == 0;
        _scene.ambient_occlusion.half_resolution = true;
        _scene.ambient_occlusion.radius = _radius * .12f;
        for (size_t i = 0; i < _model->skeletons.size(); ++i) {
            if (_character && _character->skeleton() == int(i))
                _poses[i] = _character->pose();
            else if (const auto* clip = _model->find_clip(_options.clip, u32(i)); clip && !_options.clip.empty())
                sample_clip(*clip, _model->skeletons[i], _options.time + _elapsed, true, _poses[i]);
            compute_joint_matrices(_model->skeletons[i], _poses[i], _joints[i]);
        }
        const auto placement = _character ? _character->placement() : Mat4f::translation(_offset);
        for (size_t i = 0; i < _model->parts.size(); ++i) {
            if (_options.part >= 0 && int(i) != _options.part)
                continue;
            const auto& part = _model->parts[i];
            const auto transform =
                placement * (part.node >= 0 ? _model->part_transform(i, _joints.at(size_t(_model->node_skeleton)))
                                            : part.transform);
            if (part.skin >= 0)
                (void)_scene.draw_skinned(part.mesh, _joints.at(size_t(part.skin)), transform, _materials[i]);
            else
                (void)_scene.draw(part.mesh, transform, _materials[i]);
        }
        if (_options.ground)
            (void)_scene.draw(_box,
                              Mat4f::translation(floor + Vec3f{0, -_radius * .012f, 0}) *
                                  Mat4f::scaling({_radius * 4, _radius * .02f, _radius * 4}),
                              {.color = Color::rgb(95, 101, 109), .roughness = .85f});
        if (_options.ground && _character) {
            // Lines that stay where they are as it goes by: a unit apart (a metre), or ten or a tenth for its size.
            const float apart = std::pow(10.f, std::round(std::log10(_radius))), reach = _radius * 2;
            const Material3D line{.color = Color::rgb(58, 63, 71), .casts_shadow = false, .roughness = .85f};
            const auto across = [&](float middle, auto&& place) {
                for (float at = std::ceil((middle - reach) / apart) * apart; at < middle + reach; at += apart)
                    place(at);
            };
            const float thin = _radius * .012f, high = _radius * .001f;
            across(floor.x, [&](float x) {
                (void)_scene.draw(_box, Mat4f::translation({x, 0, floor.z}) * Mat4f::scaling({thin, high, reach * 2}),
                                  line);
            });
            across(floor.z, [&](float z) {
                (void)_scene.draw(_box, Mat4f::translation({floor.x, 0, z}) * Mat4f::scaling({reach * 2, high, thin}),
                                  line);
            });
        }
        if (_options.bounds) {
            const auto bounds = _model->bounds;
            (void)_scene.draw(
                _box, placement * Mat4f::translation(bounds.center()) * Mat4f::scaling(bounds.size()),
                {.color = Color::rgb(100, 240, 170), .unlit = true, .casts_shadow = false, .wireframe = true});
        }
        if (!_renderer->render(_view, _scene))
            throw std::runtime_error("asset preview render failed");
        _diagnostics_active = ctx.debug_options && bool(ctx.debug_options->record_status);
        record_render3d_diagnostics(ctx.debug_options, _renderer->stats(), _view.size());
        const auto logical = renderer.output_size();
        renderer.draw_texture(_view.texture(), {0, 0, float(logical.x), float(logical.y)});
        _ui.begin(ctx.input, renderer);
        if (_options.skeleton)
            draw_skeletons(renderer, placement);
        hud(renderer);
        if (_character && _options.panel)
            _character->panel(_ui, {float(logical.x), float(logical.y)});
        show_error({float(logical.x), float(logical.y)});
        _ui.end();
    }
    void write_report(JsonWriter& json) const override {
        json.field("model", _options.model.generic_string())
            .field("shape", _options.shape)
            .field("materials", _sidecar.generic_string())
            .field("variant", _options.variant)
            .field("mode", modes[_options.mode])
            .field("part", _options.part)
            .field("reloads", _reloads)
            .field("reload_error", _error)
            .field("frozen", _frozen)
            .field("bounds", _options.bounds)
            .field("ground", _options.ground)
            .field("shadows", _options.shadows)
            .field("ao", _options.ao)
            .field("orthographic", _options.orthographic)
            .field("hud", _options.hud)
            .field("skeleton", _options.skeleton);
        if (_character)
            _character->write_report(json);
        json.field("diagnostics_active", _diagnostics_active).field("time", _options.time + _elapsed);
        if (!_model)
            return;
        json.field("width", _view.size().x)
            .field("height", _view.size().y)
            .field("source_parts", u64(_model->parts.size()))
            .field("skeletons", u64(_model->skeletons.size()))
            .field("clips", u64(_model->clips.size()))
            .field("material_binding", bool(_binding));
        const auto& stats = _renderer->stats();
        json.field("draws", stats.draws)
            .field("triangles", stats.triangles)
            .field("feature_bytes", stats.feature_bytes);
        const auto bounds = _model->bounds;
        json.key("bounds_min").begin_array().value(bounds.min.x).value(bounds.min.y).value(bounds.min.z).end_array();
        json.key("bounds_max").begin_array().value(bounds.max.x).value(bounds.max.y).value(bounds.max.z).end_array();
        json.key("parts").begin_array();
        for (size_t i = 0; i < _model->parts.size(); ++i) {
            const auto& part = _model->parts[i];
            const auto& m = _binding ? _binding->materials[i] : part.material;
            const auto base = m.base_color_linear();
            json.begin_object()
                .field("index", u64(i))
                .field("name", part.name)
                .field("triangles", part.mesh.triangle_count())
                .field("textured", bool(m.texture))
                .field("normal_map", bool(m.normal))
                .field("mr_map", bool(m.metallic_roughness))
                .field("metallic", m.metallic)
                .field("roughness", m.roughness)
                .key("base_color_linear")
                .begin_array()
                .value(base.r)
                .value(base.g)
                .value(base.b)
                .value(base.a)
                .end_array()
                .key("base_srgba")
                .begin_array()
                .value(u32(m.color.r))
                .value(u32(m.color.g))
                .value(u32(m.color.b))
                .value(u32(m.color.a))
                .end_array()
                .end_object();
        }
        json.end_array().key("diagnostics").begin_array();
        for (const auto& diagnostic : _assets->diagnostics())
            json.value(diagnostic);
        json.end_array();
    }
};
} // namespace
} // namespace kin::asset_preview

int main(int argc, char** argv) {
    try {
        auto options = kin::asset_preview::parse(argc, argv);
        if (options.help) {
            std::cout << "kin_asset_preview --model FILE [--root ASSET_ROOT] [--materials FILE] [--variant NAME]\n"
                         "kin_asset_preview --materials FILE [--shape sphere|cube|plane] [--variant NAME]"
                         " [--root ASSET_ROOT]\n"
                         "  --watch reload changed source files automatically\n"
                         "  --mode lit|base|normals|uv|metallic|roughness|alpha|wireframe\n"
                         "  --part N --clip NAME --time SECONDS --turntable DEGREES_PER_SECOND --skeleton\n"
                         "  --animator FILE.kinanimator --set PARAMETER=VALUE --turn DEGREES_PER_SECOND --no-panel\n"
                         "  --bounds --hud --ao --ortho --no-ground --no-shadows --inspect\n"
                         "  --width 960 --height 640 --yaw 35 --pitch 25\n"
                         "  Standard Kin --headless --frames=N --screenshot=FILE --report=FILE --server --profile\n"
                         "  F1 runtime diagnostics; F2 timing capture; H preview HUD\n";
            return 0;
        }
        const auto headless = kin::parse_headless_options(int(options.runtime.size()), options.runtime.data());
        kin::WindowedAppConfig window{.title = "Kin asset preview",
                                      .width = options.width,
                                      .height = options.height,
                                      .max_fps = 60,
                                      .input_map = kin::asset_preview::input_map()};
        kin::FileWatcher files;
        kin::SceneManager scenes;
        scenes.push(std::make_unique<kin::asset_preview::Preview>(std::move(options), files));
        return kin::run_scene_app(
            {.window = window, .headless = headless, .render_headless = true, .file_watcher = &files}, scenes);
    } catch (const std::exception& error) {
        std::cerr << "Asset preview: " << error.what() << '\n';
        return 1;
    }
}
