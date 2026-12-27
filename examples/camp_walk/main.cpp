// Small authored 3D host: sample commands, load/step/render and draw UI.
// Player gameplay lives in gameplay.hpp; content uses the shared scene/prefab APIs.
#include "audio.hpp"
#include "gameplay.hpp"
#include "graphics.hpp"

#include <array>
#include <cmath>
#include <iostream>
#include <kin/assets/content.hpp>
#include <kin/core/json.hpp>
#include <kin/ecs/system.hpp>
#include <kin/platform/log.hpp>
#include <kin/render3d/mesh3d.hpp>
#include <kin/runtime/run_report.hpp>
#include <kin/runtime/scene_app.hpp>
#include <kin/scene/scene_session3d.hpp>
#include <kin/ui2/text.hpp>
#include <sstream>
#include <stdexcept>

namespace {
using namespace kin;
enum class Demo { Off, Once, Loop };

class Camp final : public Scene {
    std::filesystem::path _root;
    Demo _demo;
    bool _overview;
    bool _wet;
    Mesh3D _puddle;
    std::optional<GraphicsPreset3D> _preset;
    SaveStore _settings{{.game_id = "camp_walk", .game_version = KIN_GAME_VERSION}};
    std::string _graphics_report, _graphics_label;
    Renderer3D* _renderer = nullptr;
    std::unique_ptr<Assets3D> _assets;
    std::unique_ptr<SceneSession3D> _session;
    camp_walk::InputMapper _mapper;
    std::unique_ptr<Gamepads> _pads;
    std::unique_ptr<camp_walk::FootstepAudio> _audio;
    bool _pad_connected = false;
    bool _edited = false, _edit_collision = false, _edit_particles = false;
    int _live_edits = 0;
    std::string _error;
    void diagnostic(const Diagnostics3D& errors) {
        _error = diagnostics3d_text(errors);
        KIN_LOG_ERROR("camp", _error);
    }
    bool edit_camp() {
        auto barrel = _session->entity("brass-barrel"), smoke = _session->entity("campfire.low-smoke");
        const auto old_body = _session->bodies()->body_of(barrel.raw());
        const auto old_volume = _session->physics()->shape(old_body).volume();
        const auto alive = smoke.get<ParticleEmitter3D>()->system.count();
        const float scale = _edited ? 2.62f : 3.5f;
        // Typed configuration; per-frame gameplay state uses native APIs below.
        const auto refused = [&](const Status3D& result) {
            if (result)
                return false;
            diagnostic(result.diagnostics);
            return true;
        };
        if (refused(_session->reconfigure<Transform3D>(_session->handle(barrel),
                                                       [&](auto& t) { t.scale = {scale, scale, scale}; })) ||
            refused(_session->reconfigure<ModelMaterials3D>(
                _session->handle(barrel), [&](auto& material) { material.variant = _edited ? "brass" : "blue"; })) ||
            refused(_session->reconfigure<ParticleEmitter3D>(
                _session->handle(smoke), [&](auto& emitter) { emitter.system.desc.rate = _edited ? 6 : 12; }))) {
            return false;
        }
        const auto new_body = _session->bodies()->body_of(barrel.raw());
        const auto new_volume = _session->physics()->shape(new_body).volume();
        _edit_collision = new_body != old_body && (_edited ? new_volume < old_volume : new_volume > old_volume);
        _edit_particles = smoke.get<ParticleEmitter3D>()->system.count() == alive;
        _edited = !_edited;
        ++_live_edits;
        _error.clear();
        return _edit_collision && _edit_particles;
    }

public:
    Camp(std::filesystem::path root, Demo demo, bool overview, bool wet, std::optional<GraphicsPreset3D> preset)
        : _root(std::move(root)), _demo(demo), _overview(overview), _wet(wet), _preset(preset) {}
    std::string_view name() const override { return "Camp walk"; }
    void on_enter(SceneContext& context) override {
        _renderer = context.renderer3d;
        if (!_renderer)
            throw std::runtime_error("runtime 3D renderer was not enabled");
        _assets = std::make_unique<Assets3D>(*_renderer, _root);
        if (_wet) {
            const auto puddle = _renderer->create_mesh(meshes::plane({4, 2.25f}));
            if (!puddle)
                throw std::runtime_error("cannot create puddle mesh");
            _puddle = *puddle;
        }
        SceneSession3DOptions options;
        options.viewport = {960, 540};
        options.view.samples = 1;
        options.physics = World3DConfig{.max_bodies = 128,
                                        .max_body_pairs = 512,
                                        .max_contact_constraints = 512,
                                        .temp_memory_bytes = 2u * 1024u * 1024u,
                                        .single_threaded = true,
                                        .max_events = 256};
        options.max_runtime_prefabs = 8;
        options.max_runtime_entities = 16;
        options.max_spawn_entities = 4;
        options.max_pending_commands = 8;
        options.register_components = camp_walk::register_components;
        if (!_preset)
            _preset = context.app.headless() || _demo != Demo::Off ? GraphicsPreset3D::Auto
                                                                   : camp_walk::saved_graphics(_settings);
        options.initialize = [this](SceneSession3DContext& scene) {
            camp_walk::install(scene);
            camp_walk::install_graphics(scene, *_preset, _renderer->capabilities());
        };
        options.compose = [this](SceneSession3DContext& context, Scene3D& scene) {
            if (_overview)
                scene.camera = Camera3D::look_at({7, 10, 9}, {0, 0, 0}, 50);
            else
                camp_walk::compose(context, scene);
            if (_wet) {
                scene.lights.shadow_area = {{-12, -1, -12}, {12, 6, 12}};
                scene.ssr.enabled = true;
                const Material3D water{.color = Color::rgb(66, 94, 103), .metallic = 0.6f, .roughness = 0.08f};
                (void)scene.draw(_puddle, Mat4f::trs({0, 0.02f, 1.7f}, {}, {1, 1, 1}), water);
            }
        };
        _session = std::make_unique<SceneSession3D>(*_renderer, *_assets, options);
        if (auto loaded = _session->load("scenes/camp-play.kinscene"); !loaded) {
            diagnostic(loaded.diagnostics);
            throw std::runtime_error("camp could not load");
        }
        if (!camp_walk::prepare(*_session))
            throw std::runtime_error("camp gameplay could not start");
        _pads = std::make_unique<Gamepads>();
        _audio = std::make_unique<camp_walk::FootstepAudio>(context.app.headless());
    }
    void on_exit(SceneContext&) override {
        _audio.reset();
        _pads.reset();
        _session.reset();
        _puddle = {};
        _assets.reset();
        _renderer = nullptr;
    }
    kin::EcsWorld* world() override { return _session ? _session->world() : nullptr; }
    void collect_actions(InputActionContext& actions) const override { camp_walk::collect_actions(actions); }
    void update(SceneContext& ctx) override {
        const auto& pad = _pads->poll();
        _pad_connected = pad.connected;
        const auto live = _mapper.sample(ctx.input, pad, ctx.dt);
        if (live.quit) {
            ctx.app.quit();
            return;
        }
        const auto steps = camp_walk::state(*_session->world()).progress.steps;
        const auto script_step = _demo == Demo::Loop ? steps % 240 : steps;
        const auto commands = _demo != Demo::Off ? camp_walk::demo_commands(script_step) : live;
        if (commands.restart || commands.refresh || camp_walk::state(*_session->world()).restart_requested) {
            if (!camp_walk::restart(*_session, commands.refresh)) {
                diagnostic(_session->diagnostics());
                if (ctx.report) {
                    ctx.report->fail("camp restart failed");
                    ctx.app.quit();
                    return;
                }
                if (!camp_walk::state(*_session->world()).prepared) {
                    ctx.app.quit();
                    return;
                }
            } else {
                _edited = false;
                _error.clear();
                _graphics_report.clear();
            }
        }
        if (commands.graphics) {
            using Preset = GraphicsPreset3D;
            const auto next = *_preset == Preset::Auto     ? Preset::Low
                              : *_preset == Preset::Low    ? Preset::Medium
                              : *_preset == Preset::Medium ? Preset::High
                                                           : Preset::Auto;
            if (auto result = camp_walk::change_graphics(*_session, next, _renderer->capabilities()); result) {
                _preset = next;
                _graphics_report.clear();
                if (!ctx.app.headless() && !camp_walk::save_graphics(_settings, next).ok)
                    KIN_LOG_WARN("camp", "Could not save the graphics preset");
            } else {
                diagnostic(result.diagnostics);
                if (ctx.report)
                    ctx.report->fail(_error);
            }
        }
        if (commands.edit && !edit_camp() && ctx.report)
            ctx.report->fail("live camp editing/collision/particle preservation check failed");
        camp_walk::submit(*_session->world(), commands.player);
        if (auto stepped = _session->step(ctx.dt); !stepped) {
            diagnostic(stepped.diagnostics);
            if (ctx.report)
                ctx.report->fail(_error);
            ctx.app.quit();
            return;
        }
        const auto& game = camp_walk::state(*_session->world());
        const auto camera = _session->entity("camera");
        auto listener = camera.get<SceneCamera3D>()->camera;
        listener.position = camera.get<Transform3D>()->position;
        listener.rotation = camera.get<Transform3D>()->rotation;
        _audio->step({game.footstep_positions.data(), game.footstep_count}, listener, ctx.dt);
        if (_demo != Demo::Off && script_step == 229 &&
            (!camp_walk::demo_passed(game) || _session->runtime_prefabs() != 2)) {
            if (ctx.report)
                ctx.report->fail("camp gameplay movement/collection/pushing/reset/lifetime check failed");
            ctx.app.quit();
        }
    }
    void render(SceneContext& ctx) override {
        ctx.renderer.clear();
        camp_walk::present(*_session, ctx.alpha, ctx.app.frame_stats().raw_frame_time);
        if (auto rendered = _session->render(ctx.alpha); !rendered) {
            diagnostic(rendered.diagnostics);
            if (ctx.report)
                ctx.report->fail(_error);
            return;
        }
        if (_graphics_report.empty()) {
            const auto& graphics = *_session->world()->raw().get<camp_walk::Graphics>();
            std::ostringstream stream;
            JsonWriter json(stream, false);
            write_graphics_diagnostics3d(json, graphics.selection, *_renderer, *_session->view());
            _graphics_report = stream.str();
            _graphics_label = "F7 Graphics " + std::string(graphics_preset_name3d(*_preset));
            if (*_preset == GraphicsPreset3D::Auto)
                _graphics_label += "/" + std::string(graphics_preset_name3d(graphics.selection.selected));
            KIN_LOG_INFO("graphics", _graphics_report);
        }
        ctx.renderer.draw_texture(_session->view()->texture(), {0, 0, 960, 540});
        ctx.renderer.fill_rect({0, 0, 960, 88}, Color::rgba(15, 20, 30, 225));
        ui2::draw_text(ctx.renderer,
                       _pad_connected ? "LS move  A jump  LS click sprint  B crouch"
                                      : "WASD move  SPACE jump  SHIFT sprint  C crouch",
                       {14, 8}, 2, colors::white);
        ui2::draw_text(ctx.renderer,
                       _pad_connected ? "X collect  Y push crate  START restart"
                                      : "E collect   F push crate   R restart   ESC exit",
                       {14, 34}, 2, colors::white);
        ui2::draw_text(ctx.renderer, _pad_connected ? "RS orbit" : "RMB orbit", {650, 8}, 2, Color::rgb(150, 220, 190));
        ui2::draw_text(ctx.renderer, _graphics_label, {650, 62}, 2, Color::rgb(150, 220, 190));
        const auto& game = camp_walk::state(*_session->world());
        const auto verb = game.nearby >= 0 ? camp_walk::Collect : game.push_focus.verb;
        const auto prompt = camp_walk::interaction_prompt(verb, _pad_connected);
        const auto hint = game.pickup.target ? std::string("   Picking up...")
                          : prompt.empty()   ? std::string{}
                                             : "   " + std::string(prompt);
        const auto objective = game.collected == 3
                                   ? std::string("Camp stocked! R to play again")
                                   : std::string("Find supplies: ") + std::to_string(game.collected) + " / 3" + hint;
        ui2::draw_text(ctx.renderer, objective, {14, 62}, 2, Color::rgb(150, 235, 180));
        const auto* controller = _session->entity("player").get<CharacterController3D>();
        ui2::draw_text(ctx.renderer, controller->state.ground == CharacterGround3D::OnGround ? "Grounded" : "Airborne",
                       {650, 34}, 2, Color::rgb(150, 220, 190));
        if (!_error.empty())
            ui2::draw_text(ctx.renderer, "Gameplay operation failed; see diagnostic.", {14, 96}, 2,
                           Color::rgb(255, 170, 100));
    }
    void write_report(JsonWriter& json) const override {
        json.field("camera", _overview ? "overview" : "follow");
        if (!_graphics_report.empty())
            json.key("graphics").raw(_graphics_report);
        const auto& game = camp_walk::state(*_session->world());
        const auto& p = game.progress;
        json.field("steps", p.steps)
            .field("grounded_steps", p.grounded)
            .field("airborne_steps", p.airborne)
            .field("jumped", p.jumped)
            .field("crouched", p.crouched)
            .field("moved", p.moved)
            .field("input_steps", p.input_steps)
            .field("movement_steps", p.movement_steps)
            .field("interaction_steps", p.interaction_steps);
        json.field("live_edits", _live_edits)
            .field("edit_collision_updated", _edit_collision)
            .field("edit_particles_preserved", _edit_particles);
        const auto lantern = game.lantern.root.resolve(*_session->world());
        const auto* attachment = lantern ? lantern.get<JointAttachment3D>() : nullptr;
        json.field("lantern_attached", attachment && attachment->status() == JointAttachmentStatus3D::Ready);
        json.field("pickups_started", p.pickups_started)
            .field("pickup_contacts", p.pickup_contacts)
            .field("pickups_cancelled", p.pickups_cancelled)
            .field("pickup_awards", p.pickup_awards);
        json.field("footsteps", p.footsteps)
            .field("animation_events_dropped", p.animation_events_dropped)
            .field("animation_events_unhandled", p.animation_events_unhandled)
            .field("footstep_audio_requests", _audio ? _audio->stats().played_requests : 0);
        json.field("camera_steps", p.camera_steps)
            .field("camera_following", bool(game.presentation))
            .field("camera_arm", game.presentation ? game.presentation->arm.length : 0.f);
        json.field("selected_supply", game.nearby).field("query_overflows", game.query_overflows);
        json.field("supplies_collected", game.collected)
            .field("supplies_collected_total", p.collected_total)
            .field("rounds_completed", p.rounds_completed)
            .field("level_resets", p.level_resets)
            .field("runtime_spawned_total", p.spawned_total)
            .field("crate_pushes", p.pushes)
            .field("crate_moved", p.crate_moved)
            .field("stale_handles_rejected", p.stale_handles_rejected);
        if (_session && _session->active()) {
            const auto* controller = _session->entity("player").get<CharacterController3D>();
            json.field("player_x", controller->state.position.x)
                .field("player_y", controller->state.position.y)
                .field("player_z", controller->state.position.z);
            u64 alive = 0, capacity = 0;
            u32 emitters = 0;
            _session->world()->raw().each([&](const ParticleEmitter3D& e) {
                ++emitters;
                alive += e.system.count();
                capacity += e.system.desc.max_particles;
            });
            json.field("foot_dust_alive", u64(_session->entity("foot-dust").get<ParticleEmitter3D>()->system.count()));
            json.field("particle_emitters", emitters)
                .field("particles_alive", alive)
                .field("particle_capacity", capacity);
            json.field("runtime_prefabs", u64(_session->runtime_prefabs()))
                .field("runtime_entities", u64(_session->runtime_entities()));
        }
    }
};
} // namespace
int main(int argc, char** argv) {
    try {
        Demo demo = Demo::Off;
        bool overview = false, wet = false;
        std::optional<kin::GraphicsPreset3D> preset;
        std::vector<char*> args{argv[0]};
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg = argv[i];
            if (arg == "--demo" || arg == "--loop-demo")
                demo = arg == "--demo" ? Demo::Once : Demo::Loop;
            else if (arg == "--wet-camp")
                wet = true;
            else if (arg.starts_with("--camera=")) {
                if (arg != "--camera=overview" && arg != "--camera=follow")
                    throw std::invalid_argument("--camera must be overview or follow");
                overview = arg == "--camera=overview";
            } else if (arg.starts_with("--graphics=") || arg == "--graphics") {
                if (arg == "--graphics" && i + 1 == argc)
                    throw std::invalid_argument("--graphics needs a preset");
                preset =
                    kin::parse_graphics_preset3d(arg == "--graphics" ? std::string_view(argv[++i]) : arg.substr(11));
                if (!preset)
                    throw std::invalid_argument("--graphics must be auto, low, medium or high");
            } else
                args.push_back(argv[i]);
        }
        auto headless = kin::parse_headless_options(int(args.size()), args.data());
        const auto root = kin::find_content_root(KIN_GAME_CONTENT, argc, argv);
        kin::SceneManager scenes;
        scenes.push(std::make_unique<Camp>(root, demo, overview, wet, preset));
        return kin::run_scene_app({.window = {.title = "Camp walk",
                                              .width = 960,
                                              .height = 540,
                                              .logical_width = 960,
                                              .logical_height = 540,
                                              .max_fps = 60,
                                              .input_map = camp_walk::input_map()},
                                   .headless = headless,
                                   .render_headless = true,
                                   .rendering_3d = true},
                                  scenes);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
