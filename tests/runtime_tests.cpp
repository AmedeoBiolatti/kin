#include <kin/platform/window.hpp>
#include <kin/assets/file_watcher.hpp>
#include <kin/core/json.hpp>
#include <kin/core/profile.hpp>
#include <kin/core/rng.hpp>
#include <kin/platform/user_data.hpp>
#include <kin/runtime/game_info.hpp>
#include <kin/l10n/localization.hpp>
#include <kin/ui2/context.hpp>
#include <kin/ui2/geometry.hpp>
#include <kin/ui2/widgets.hpp>
#include <kin/runtime/debug_overlay.hpp>
#include <kin/runtime/run_report.hpp>
#include <kin/runtime/scene_app.hpp>
#include <kin/runtime/windowed_app.hpp>

#include <cassert>
#include <algorithm>
#include <chrono>
#include <thread>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#ifdef KIN_TEST_COVERED_WINDOW
#include <SDL3/SDL.h>
static bool covered = false;
extern "C" SDL_WindowFlags SDLCALL __real_SDL_GetWindowFlags(SDL_Window*);
extern "C" SDL_WindowFlags SDLCALL __wrap_SDL_GetWindowFlags(SDL_Window* window) {
    return __real_SDL_GetWindowFlags(window) | (covered ? SDL_WINDOW_OCCLUDED : 0);
}

void test_covered_frame_rate() {
    // At 20 Hz the 33 ms clamp would throw away a third of the simulation time.
    kin::App app{{.fixed_dt = 1.f / 60, .max_frame_time = 1.f / 30, .max_steps = 8, .unseen_max_fps = 20}};
    app.create_window({.width = 32, .height = 32});
    covered = true;
    float elapsed = 0, simulated = 0;
    app.run([&](float dt) { simulated += dt; }, [&](float) {
        const auto& stats = app.frame_stats();
        // Ignore time lost to unrelated scheduling stalls on a busy builder.
        elapsed += std::min(stats.raw_frame_time, 0.045f);
        if (elapsed >= 0.30f)
            app.quit();
    });
    covered = false;
    assert(simulated > 0.85f * elapsed);
}
#endif

namespace {

bool has_log_event(const std::vector<kin::LogEvent>& events,
                   std::string_view category,
                   std::string_view message) {
    return std::ranges::any_of(events, [&](const kin::LogEvent& event) {
        return event.category == category && event.message == message;
    });
}

class RuntimeActionScene final : public kin::Scene {
public:
    void collect_actions(kin::InputActionContext& context) const override {
        context.add("start", "Start");
    }
};

// Records the seed it observed and exposes it through the run report so the test
// can assert that --seed reached the scene deterministically.
class SeededReportScene final : public kin::Scene {
public:
    std::string_view name() const override { return "Seeded"; }

    void update(kin::SceneContext& ctx) override {
        KIN_PROFILE_SCOPE("seeded.update");
        _observed = kin::rng_u32(ctx.rng);
        _step_key = kin::rng_u32(kin::fold_in(ctx.rng, ctx.step));
        _steps += (_steps.empty() ? "" : ",") + std::to_string(ctx.step);
        ++_frames;
    }
    void render(kin::SceneContext& ctx) override { _render_step = static_cast<kin::i64>(ctx.step); }

    void write_report(kin::JsonWriter& json) const override {
        json.field("observed", _observed);
        json.field("step_key", _step_key);
        json.field("steps", _steps);
        json.field("render_step", _render_step);
        json.field("frames", _frames);
    }

private:
    kin::u32 _observed = 0;
    kin::u32 _step_key = 0;
    std::string _steps;
    kin::i64 _render_step = -1;
    kin::i32 _frames = 0;
};

// Fails on its second update to exercise the fail-early + exit-code contract.
class FailingScene final : public kin::Scene {
public:
    std::string_view name() const override { return "Failing"; }

    void update(kin::SceneContext& ctx) override {
        ++_frames;
        if (_frames == 2 && ctx.report) {
            ctx.report->fail("boom");
        }
    }

    void write_report(kin::JsonWriter& json) const override {
        json.field("frames", _frames);
    }

private:
    kin::i32 _frames = 0;
};

// A label too narrow for its text.
class TightLabelScene final : public kin::Scene {
public:
    std::string_view name() const override { return "Tight"; }
    void update(kin::SceneContext& ctx) override {
        _ui.begin(ctx.input, ctx.renderer);
        kin::ui2::Label label{.bounds = {0, 0, 20, 40}, .text = "Much too long"};
        kin::ui2::run(_ui, label);
        kin::ui2::Label fitted{.bounds = {0, 40, 60, 40}, .text = "Fits with dots", .overflow = kin::ui2::TextOverflow::Ellipsis};
        kin::ui2::run(_ui, fitted);
        _ui.end();
    }

private:
    kin::ui2::Context _ui;
};

// Looks its text up through kin::tr, as game code would.
class TextScene final : public kin::Scene {
public:
    std::string_view name() const override { return "Text"; }

    void update(kin::SceneContext&) override { _shown = kin::tr("menu.play") + "|" + kin::tr("menu.unknown"); }

    void write_report(kin::JsonWriter& json) const override { json.field("shown", _shown); }

private:
    std::string _shown;
};

} // namespace

// A frame rate cap paces a windowed loop to deadlines; headless runs ignore it.
void test_frame_rate_cap() {
    const auto seconds_for = [](kin::WindowedAppConfig config, int frames, float* waited) {
        int drawn = 0;
        const auto start = std::chrono::steady_clock::now();
        kin::run_windowed_app(config, [](kin::FrameContext&) {}, [&](kin::FrameContext& ctx) {
            if (waited) {
                *waited += ctx.app.frame_stats().pacing_wait;
            }
            ctx.renderer.clear(0, 0, 0);
            ctx.renderer.present();
            if (++drawn == frames) {
                ctx.app.quit();
            }
        });
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    };

    float waited = 0.0f;
    const double capped = seconds_for({.title = "cap-test", .width = 32, .height = 32, .max_fps = 50.0f, .hidden = true},
                                      11, &waited);
    assert(capped >= 10 * 0.020 * 0.9); // ten 20 ms periods between eleven frames
    assert(waited > 0.0f);              // and the loop says it slept for them

    // A frame over its period is not made later still: the next starts at once.
    // Each of these takes 30 ms against a 20 ms period (a wait after each
    // would take them to 50 ms).
    float late_waited = 0.0f;
    int slow = 0;
    kin::run_windowed_app({.title = "cap-late", .width = 32, .height = 32, .max_fps = 50.0f, .hidden = true},
                          [](kin::FrameContext&) {}, [&](kin::FrameContext& ctx) {
                              if (slow > 0) {
                                  late_waited += ctx.app.frame_stats().pacing_wait;
                              }
                              ctx.renderer.clear(0, 0, 0);
                              ctx.renderer.present();
                              std::this_thread::sleep_for(std::chrono::milliseconds(30));
                              if (++slow == 8) {
                                  ctx.app.quit();
                              }
                          });
    assert(late_waited < 0.005f);

    // Headless runs are never paced: six frames at a 5 fps cap would take a second.
    const double headless = seconds_for({.title = "cap-headless", .width = 32, .height = 32, .mode = kin::AppMode::Headless,
                                         .max_fps = 5.0f, .max_frames = 6, .hidden = true},
                                        6, nullptr);
    assert(headless < 0.5);

    kin::App app{{.mode = kin::AppMode::Headless, .max_fps = 30.0f}};
    assert(app.max_fps() == 30.0f);
    app.set_max_fps(-1.0f);
    assert(app.max_fps() == 0.0f); // no cap
}

// A settings menu turns vsync on and off while the game runs; the loop, which paces frames that wait for nothing, knows.
void test_vsync_while_running() {
    std::vector<bool> waits;
    bool has_vsync = true;
    kin::run_windowed_app({.title = "vsync-test", .width = 32, .height = 32, .vsync = false, .hidden = true},
                          [](kin::FrameContext&) {}, [&](kin::FrameContext& ctx) {
                              const std::size_t frame = waits.size();
                              has_vsync = ctx.renderer.backend_name() != "compact";
                              assert(frame == 0 || ctx.app.vsync() == waits.back());
                              if (frame == 1 || frame == 3) {
                                  ctx.renderer.set_vsync(frame == 1);
                                  assert(ctx.renderer.vsync() == (has_vsync && frame == 1)); // as asked, for the menu to show
                              }
                              ctx.renderer.clear(0, 0, 0);
                              ctx.renderer.present();
                              waits.push_back(ctx.renderer.vsync());
                              if (waits.size() == 5) {
                                  ctx.app.quit();
                              }
                          });
    assert(waits[1] == has_vsync && waits[2] == has_vsync);
    assert(waits[3] == waits[0] && waits[4] == waits[0]); // off, or on still where the display has nothing else
}

int main() {
#ifndef KIN_EXPERIMENTAL_3D
    {
        kin::SceneManager scenes;
        assert(kin::run_scene_app({.rendering_3d = true}, scenes) == 1);
    }
#endif
    test_frame_rate_cap();
#ifdef KIN_TEST_COVERED_WINDOW
    test_covered_frame_rate();
#endif
    test_vsync_while_running();
    char arg0[] = "game";
    char arg1[] = "--headless";
    char arg2[] = "--list-actions";
    char arg3[] = "--frames=3";
    char* argv[] = {arg0, arg1, arg2, arg3};
    const kin::HeadlessOptions options = kin::parse_headless_options(4, argv);
    assert(options.enabled);
    assert(options.list_actions);
    assert(options.frames == 3);

    char profile_arg[] = "--profile-render";
    char* profile_argv[] = {arg0, profile_arg, arg3};
    const kin::HeadlessOptions profile_options = kin::parse_headless_options(3, profile_argv);
    assert(profile_options.enabled);
    assert(profile_options.profile_render);
    assert(profile_options.frames == 3);

    char runtime_profile_arg[] = "--profile";
    char profile_lines_arg[] = "--profile-lines";
    char profile_json_arg[] = "--profile-json=profile.json";
    char profile_text_arg[] = "--profile-text";
    char profile_text_path_arg[] = "profile.txt";
    char* runtime_profile_argv[] = {
        arg0,
        runtime_profile_arg,
        profile_lines_arg,
        profile_json_arg,
        profile_text_arg,
        profile_text_path_arg,
        arg3,
    };
    const kin::HeadlessOptions runtime_profile_options = kin::parse_headless_options(7, runtime_profile_argv);
    assert(!runtime_profile_options.enabled); // profiles the window; --headless for a pass
    assert(runtime_profile_options.profile);
    assert(runtime_profile_options.profile_lines);
    assert(runtime_profile_options.profile_json_path == "profile.json");
    assert(runtime_profile_options.profile_text_path == "profile.txt");
    assert(runtime_profile_options.frames == 3);

    char info_arg[] = "--game-info";
    char* info_argv[] = {arg0, info_arg};
    const kin::HeadlessOptions info_options = kin::parse_headless_options(2, info_argv);
    assert(info_options.enabled);
    assert(info_options.print_game_info);

    char seed_arg[] = "--seed=99";
    char report_arg[] = "--report";
    char report_path_arg[] = "out.json";
    char* seed_argv[] = {arg0, seed_arg, report_arg, report_path_arg};
    const kin::HeadlessOptions seed_options = kin::parse_headless_options(4, seed_argv);
    assert(seed_options.seed == 99);
    assert(seed_options.enabled);
    assert(seed_options.report_path == "out.json");

    char log_arg[] = "--log";
    char log_path_arg[] = "kin.jsonl";
    char log_level_arg[] = "--log-level=debug";
    char log_format_arg[] = "--log-format";
    char log_format_value[] = "jsonl";
    char bad_log_level_arg[] = "--log-level=nope";
    char* log_argv[] = {arg0, log_arg, log_path_arg, log_level_arg, log_format_arg, log_format_value, bad_log_level_arg};
    const kin::HeadlessOptions log_options = kin::parse_headless_options(7, log_argv);
    assert(log_options.log_path == "kin.jsonl");
    assert(log_options.log_level && *log_options.log_level == kin::LogLevel::Debug);
    assert(log_options.log_format && *log_options.log_format == kin::LogFormat::JsonLines);
    assert(log_options.invalid_log_option);

    kin::GameInfo info{
        .id = "runtime-test",
        .title = "Runtime Test",
        .version = "0.1",
        .description = "Runtime metadata smoke test",
        .window = {
            .width = 320,
            .height = 180,
            .logical_width = 160,
            .logical_height = 90,
            .integer_scale = true,
            .resizable = true,
            .borderless = true,
        },
        .tags = {"test", "headless"},
    };
    kin::set_field(info, "mode", "metadata");
    kin::set_field(info, "mode", "runtime");
    assert(kin::field(info, "mode") != nullptr);
    assert(*kin::field(info, "mode") == "runtime");

    kin::WindowedAppConfig metadata_window = kin::window_config(info);
    assert(metadata_window.title == "Runtime Test");
    assert(metadata_window.width == 320);
    assert(metadata_window.logical_height == 90);
    assert(metadata_window.integer_scale);
    assert(metadata_window.resizable);
    assert(metadata_window.borderless);

    kin::InputMap input;
    input.bind("quit", kin::Key::Escape);

    std::vector<kin::LogEvent> runtime_log_events;
    kin::set_logger_config({
        .min_level = kin::LogLevel::Debug,
        .format = kin::LogFormat::Text,
        .sdl_sink = false,
        .memory_events = &runtime_log_events,
    });

    int frames = 0;
    kin::run_windowed_app({
        .title = "runtime-test",
        .width = 64,
        .height = 64,
        .logical_width = 64,
        .logical_height = 64,
        .hidden = true,
        .borderless = true,
        .input_map = input,
    }, [&](kin::FrameContext& ctx) {
        assert(&ctx.input == &ctx.app.input());
        assert(ctx.window.borderless());
        assert(ctx.dt >= 0.0f);

        ++frames;
        if (frames == 2) {
            ctx.app.quit();
        }
    }, [](kin::FrameContext& ctx) {
        ctx.renderer.clear(0, 0, 0);
        ctx.renderer.present();
    });

    assert(frames == 2);
    assert(has_log_event(runtime_log_events, "runtime", "app initialized"));
    assert(has_log_event(runtime_log_events, "runtime", "window created"));
    assert(has_log_event(runtime_log_events, "runtime", "app loop stopped"));

    kin::InputMap scene_input;
    scene_input.bind("start", kin::Key::Enter);

    kin::SceneManager scenes;
    scenes.push(std::make_unique<RuntimeActionScene>());

    std::ostringstream actions;
    kin::run_scene_app({
        .window = {
            .title = "runtime-scene-test",
            .width = 64,
            .height = 64,
            .logical_width = 64,
            .logical_height = 64,
            .input_map = scene_input,
        },
        .headless = {
            .enabled = true,
            .list_actions = true,
        },
        .action_output = &actions,
    }, scenes);

    const std::string report = actions.str();
    assert(report.find("start: Start [Enter]") != std::string::npos);

#if KIN_ENABLE_RUNTIME_ASSETS
    // A headless run never polls the game's file watcher, so its data stays as
    // it was when the run began: deterministic, whatever changes on disk.
    {
        const std::filesystem::path watched = std::filesystem::temp_directory_path() / "kin-runtime-watched.txt";
        std::ofstream{watched} << "a";
        kin::FileWatcher files;
        int reloads = 0;
        files.watch(watched, [&](const std::filesystem::path&) { ++reloads; });
        std::ofstream{watched} << "changed";
        kin::SceneManager watched_scenes;
        watched_scenes.push(std::make_unique<RuntimeActionScene>());
        kin::run_scene_app({
            .window = {.title = "runtime-watch-test", .width = 64, .height = 64},
            .headless = {.enabled = true, .frames = 5},
            .file_watcher = &files,
        }, watched_scenes);
        assert(reloads == 0);
        files.poll_now();
        files.poll_now();
        assert(reloads == 1); // the change was there to see
        std::filesystem::remove(watched);
    }

#endif

    // An error that escapes a frame (a lost GPU device) stops the game with exit code 1, the reason in its report,
    // instead of leaving run_scene_app (a game's main that does not catch it ends in std::terminate).
    {
        struct FailingScene final : kin::Scene {
            void update(kin::SceneContext&) override { throw std::runtime_error("the GPU device was lost (test)"); }
        };
        kin::SceneManager failing;
        failing.push(std::make_unique<FailingScene>());
        std::ostringstream failed_report;
        const int code = kin::run_scene_app({
            .window = {.title = "runtime-error-test", .width = 64, .height = 64},
            .headless = {.enabled = true, .frames = 3},
            .report_output = &failed_report,
        }, failing);
        assert(code == 1);
        assert(failed_report.str().find("runtime-error-test stopped because of an error.") != std::string::npos);
        assert(failed_report.str().find("the GPU device was lost (test)") != std::string::npos);
    }

    std::ostringstream metadata;
    kin::run_scene_app({
        .window = kin::window_config(info),
        .headless = {
            .enabled = true,
            .print_game_info = true,
        },
        .game = &info,
        .game_info_output = &metadata,
    }, scenes);

    const std::string metadata_report = metadata.str();
    assert(metadata_report.find("id: runtime-test") != std::string::npos);
    assert(metadata_report.find("mode: runtime") != std::string::npos);
    assert(metadata_report.find("borderless") != std::string::npos);

    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "kin-runtime-tests";
    std::filesystem::create_directories(dir);
    const std::filesystem::path info_path = dir / "game.kininfo";
    kin::GameInfo with_icon = info;
    with_icon.icon = "images/icon.png";
    assert(kin::save_game_info(with_icon, info_path));
    const kin::GameInfo loaded_info = kin::load_game_info(info_path);
    assert(loaded_info.icon == "images/icon.png");
    assert(kin::window_config(loaded_info, "content").icon == std::filesystem::path("content") / "images/icon.png");
    assert(kin::window_config(loaded_info).icon.empty()); // no content root: no icon
    assert(loaded_info.id == "runtime-test");
    assert(loaded_info.title == "Runtime Test");
    assert(loaded_info.version == "0.1");
    assert(loaded_info.description == "Runtime metadata smoke test");
    assert(loaded_info.window.width == 320);
    assert(loaded_info.window.height == 180);
    assert(loaded_info.window.logical_width == 160);
    assert(loaded_info.window.logical_height == 90);
    assert(loaded_info.window.integer_scale);
    assert(loaded_info.window.resizable);
    assert(loaded_info.window.borderless);
    assert(loaded_info.tags.size() == 2);
    assert(loaded_info.tags[0] == "test");
    assert(loaded_info.tags[1] == "headless");
    assert(kin::field(loaded_info, "mode") != nullptr);
    assert(*kin::field(loaded_info, "mode") == "runtime");

    kin::RuntimeDebugOverlay overlay;
    overlay.record("update", 3.0);
    overlay.record("update", 1.0);
    overlay.record("update", 2.0);
    const kin::DebugTimingStats stats = overlay.stats("update");
    assert(stats.last_ms == 2.0);
    assert(stats.median_ms == 2.0);
    assert(stats.p99_ms == 3.0);
    assert(overlay.stats("missing").last_ms == 0.0);
    overlay.set_recording_enabled(false);
    overlay.record("inactive", 1.0);
    assert(overlay.stats("inactive").last_ms == 0.0);
#if !KIN_ENABLE_DEBUG_OVERLAY
    overlay.toggle();
    assert(!overlay.visible());
#endif
    assert(kin::key_name(kin::Key::F2) == std::string_view{"F2"});
    assert(kin::key_name(kin::Key::F12) == std::string_view{"F12"});
    overlay.start_capture();
    assert(overlay.capture_active());
    overlay.record("render.scene", 0.5);
    overlay.stop_capture();
    assert(!overlay.capture_active());
    assert(overlay.capture_available());

    // Requests for omitted runtime features must fail, not silently succeed.
#if !KIN_ENABLE_SCENE_SERVER
    {
        kin::SceneManager scenes;
        assert(kin::run_scene_app({.headless = {.server = true}}, scenes) != 0);
    }
#endif
#ifndef KIN_ENABLE_PROFILING
    {
        kin::SceneManager scenes;
        assert(kin::run_scene_app({.headless = {.profile_lines = true}}, scenes) != 0);
    }
#endif

    const kin::u64 default_pass_mask = kin::render_pass_mask::world |
        kin::render_pass_mask::effects |
        kin::render_pass_mask::ui |
        kin::render_pass_mask::debug;
    assert(overlay.options().render_pass_mask() == default_pass_mask);
    assert(overlay.options().texture_batching_enabled);
    overlay.options().pass_world_enabled = false;
    assert((overlay.options().render_pass_mask() & kin::render_pass_mask::world) == 0);
    assert((overlay.options().render_pass_mask() & kin::render_pass_mask::effects) != 0);

    // JsonWriter: nesting, escaping, and number formatting.
    {
        std::ostringstream json_out;
        kin::JsonWriter json(json_out, false);
        json.begin_object();
        json.field("name", "a\"b\\c\n");
        json.field("count", 3);
        json.field("flag", true);
        json.key("items").begin_array();
        json.value(1);
        json.value(2);
        json.end_array();
        json.end_object();
        const std::string json_text = json_out.str();
        const std::string expected = R"({"name":"a\"b\\c\n","count":3,"flag":true,"items":[1,2]})";
        assert(json_text == expected);
    }

    // Seed threading + report emission: a fixed seed produces a stable observed
    // value and a well-formed "ok" report.
    {
        kin::SceneManager seeded;
        seeded.push(std::make_unique<SeededReportScene>());
        std::ostringstream report;
        const int code = kin::run_scene_app({
            .window = {.title = "seeded", .width = 64, .height = 64},
            .headless = {.enabled = true, .frames = 3, .seed = 99},
            .report_output = &report,
        }, seeded);
        assert(code == 0);
        const std::string text = report.str();
        assert(text.find("\"status\": \"ok\"") != std::string::npos);
        assert(text.find("\"seed\": 99") != std::string::npos);
        assert(text.find("\"frames\": 3") != std::string::npos);
        assert(text.find("\"name\": \"Seeded\"") != std::string::npos);

        const kin::u32 expected = kin::rng_u32(kin::make_key(99));
        assert(text.find("\"observed\": " + std::to_string(expected)) != std::string::npos);
        // Each update knows the run's update index, so fold_in(rng, step) gives each its own key. A scene pushed
        // before the run enters during update 0 (the stack was empty) and is updated from update 1 on.
        assert(text.find("\"steps\": \"1,2\"") != std::string::npos);
        const kin::u32 step_key = kin::rng_u32(kin::fold_in(kin::make_key(99), 2));
        assert(text.find("\"step_key\": " + std::to_string(step_key)) != std::string::npos);
        assert(step_key != kin::rng_u32(kin::fold_in(kin::make_key(99), 1)));
        assert(text.find("\"render_step\": 3") != std::string::npos ||
               text.find("\"render_step\": -1") != std::string::npos);
    }

    // A windowed run keeps its pipeline record where it is told (and reads it
    // back the next time); a headless one keeps none.
    {
        const std::filesystem::path dir = std::filesystem::temp_directory_path() / "kin-pipeline-record-test";
        std::filesystem::remove_all(dir);
        const std::filesystem::path file = dir / "pipelines.txt";
        for (int run = 0; run < 2; ++run) {
            kin::SceneManager windowed;
            windowed.push(std::make_unique<SeededReportScene>());
            const int code = kin::run_scene_app({
                .window = {.title = "pipelines", .width = 64, .height = 64, .hidden = true},
                .headless = {.frames = 2},
                .pipeline_record_path = file,
            }, windowed);
            assert(code == 0);
            assert(std::filesystem::exists(file));
        }

        // Told nothing: with the game's saves, or under the window's title for a game without an id.
        const std::string id_before = kin::user_data_game_id();
        kin::set_user_data_dir_override(dir / "data");
        const auto run = [](const kin::GameInfo* game) {
            kin::SceneManager windowed;
            windowed.push(std::make_unique<SeededReportScene>());
            assert(kin::run_scene_app({.window = {.title = "My Game", .width = 64, .height = 64, .hidden = true},
                                       .headless = {.frames = 2},
                                       .game = game},
                                      windowed) == 0);
        };
        kin::set_user_data_game_id({});
        const kin::GameInfo game{.id = "my_id"};
        run(&game);
        assert(std::filesystem::exists(kin::game_data_dir("my_id") / "pipelines.txt"));
        assert(kin::user_data_game_id().empty());
        run(nullptr);
        assert(std::filesystem::exists(dir / "data" / "kin" / "my-game" / "pipelines.txt"));
        kin::set_user_data_game_id("host");
        run(&game);
        assert(kin::user_data_game_id() == "host");
        kin::set_user_data_game_id(id_before);
        kin::clear_user_data_dir_override();
        std::filesystem::remove_all(dir);
    }

#if KIN_ENABLE_RUNTIME_PROFILING
    // Runtime profile output is available for every game that uses
    // run_scene_app; no game-specific wiring is required.
    {
        kin::SceneManager profiled;
        profiled.push(std::make_unique<SeededReportScene>());
        std::ostringstream profile_json;
        std::ostringstream profile_text;
#ifdef KIN_ENABLE_PROFILING
        constexpr bool manual_profile = true;
#else
        constexpr bool manual_profile = false;
#endif
        const int code = kin::run_scene_app({
            .window = {.title = "profiled", .width = 64, .height = 64},
            .headless = {.enabled = true, .profile = true, .profile_lines = manual_profile, .frames = 3, .seed = 1},
            .profile_json_output = &profile_json,
            .profile_text_output = &profile_text,
        }, profiled);
        assert(code == 0);
        const std::string json_text = profile_json.str();
        const std::string text = profile_text.str();
        assert(json_text.find("\"schema\": \"kin.profile/1\"") != std::string::npos);
        assert(json_text.find("\"name\": \"frame\"") != std::string::npos);
        assert(json_text.find("\"name\": \"update\"") != std::string::npos);
        assert(text.find("runtime profile profiled") != std::string::npos);
        assert(text.find("render.scene") != std::string::npos);
        assert((json_text.find("seeded.update") != std::string::npos) == manual_profile);
        assert(kin::current_profile_session() == nullptr);
    }

#else
    {
        kin::SceneManager unprofiled;
        assert(kin::run_scene_app({.headless = {.enabled = true, .profile = true}}, unprofiled) != 0);
    }
#endif

    // Localization: --locale picks the language, a headless run without it shows
    // the base one, and missing text is reported (and fails the run if asked).
    {
        const char* locale_argv[] = {"game", "--locale=fr-CA", "--fail-on-missing-text"};
        const kin::HeadlessOptions locale_options = kin::parse_headless_options(3, const_cast<char**>(locale_argv));
        assert(locale_options.locale == "fr-CA" && locale_options.fail_on_missing_text);
        const char* pseudo_argv[] = {"game", "--pseudo-locale"};
        assert(kin::parse_headless_options(2, const_cast<char**>(pseudo_argv)).locale == "en-XA");

        kin::Localization l10n;
        kin::LanguageFile en{.locale = "en", .name = "English"};
        en.strings.emplace("menu.play", "Play");
        kin::LanguageFile fr{.locale = "fr", .name = "Français"};
        fr.strings.emplace("menu.play", "Jouer");
        l10n.add("test", std::vector<kin::LanguageFile>{std::move(en), std::move(fr)});
        l10n.set_locale("fr"); // the game's choice: a headless run sets it aside

        const auto run = [&](kin::HeadlessOptions options, std::string& text) {
            kin::SceneManager scenes;
            scenes.push(std::make_unique<TextScene>());
            std::ostringstream report;
            options.enabled = true;
            options.frames = 2;
            const int code = kin::run_scene_app({
                .window = {.title = "l10n", .width = 64, .height = 64},
                .headless = std::move(options),
                .report_output = &report,
                .localization = &l10n,
            }, scenes);
            text = report.str();
            return code;
        };
        std::string text;
        assert(run({}, text) == 0);
        assert(kin::active_localization() == &l10n);
        assert(text.find("\"shown\": \"Play|menu.unknown\"") != std::string::npos);
        assert(text.find("\"locale\": \"en\"") != std::string::npos);
        assert(text.find("\"missing_text\": [\n      \"menu.unknown\"") != std::string::npos);

        l10n.clear_missing_keys();
        assert(run(locale_options, text) == 1);
        assert(text.find("\"shown\": \"Jouer|menu.unknown\"") != std::string::npos);
        assert(text.find("missing text in fr: menu.unknown") != std::string::npos);

        // An Arabic run lays the UI out right to left.
        l10n.add("ar", kin::LanguageFile{.locale = "ar", .name = "Arabic"});
        kin::HeadlessOptions arabic;
        arabic.locale = "ar";
        run(arabic, text);
        assert(kin::ui2::ui_direction() == kin::TextDirection::RightToLeft);
        run({}, text);
        assert(kin::ui2::ui_direction() == kin::TextDirection::LeftToRight);
        kin::set_active_localization(nullptr);
    }

    // Text that does not fit is listed in the report, and fails the run when asked.
    {
        const char* overflow_argv[] = {"game", "--fail-on-text-overflow"};
        assert(kin::parse_headless_options(2, const_cast<char**>(overflow_argv)).fail_on_text_overflow);
        const auto run = [](bool fail) {
            kin::SceneManager scenes;
            scenes.push(std::make_unique<TightLabelScene>());
            std::ostringstream report;
            const int code = kin::run_scene_app({
                .window = {.title = "overflow", .width = 64, .height = 64},
                .headless = {.enabled = true, .frames = 3, .fail_on_text_overflow = fail},
                .report_output = &report,
            }, scenes);
            return std::pair{code, report.str()};
        };
        auto [code, text] = run(false);
        assert(code == 0);
        assert(text.find("\"ui_overflow\"") != std::string::npos);
        assert(text.find("\"text\": \"Much too long\"") != std::string::npos);
        assert(text.find("Fits with dots") == std::string::npos); // fitted: not an overflow
        std::tie(code, text) = run(true);
        assert(code == 1 && text.find("1 text overflow(s): Label \\\"Much too long\\\"") != std::string::npos);
        assert(!kin::ui2::collecting_overflows());
    }

    // Failure contract: a scene that fails stops the run early, reports the
    // reason, and yields a non-zero exit code.
    {
        kin::SceneManager failing;
        failing.push(std::make_unique<FailingScene>());
        std::ostringstream report;
        const int code = kin::run_scene_app({
            .window = {.title = "failing", .width = 64, .height = 64},
            .headless = {.enabled = true, .frames = 10},
            .report_output = &report,
        }, failing);
        assert(code == 1);
        const std::string text = report.str();
        assert(text.find("\"status\": \"failed\"") != std::string::npos);
        assert(text.find("\"failure_reason\": \"boom\"") != std::string::npos);
        // Failed on frame 2, so the run stopped early rather than running all 10.
        assert(text.find("\"frames\": 2") != std::string::npos);
    }

    return 0;
}
