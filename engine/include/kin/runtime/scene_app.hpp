#pragma once

#include <filesystem>
#include <functional>
#include <iosfwd>
#include <kin/platform/log.hpp>
#include <kin/platform/services.hpp>
#include <kin/platform/services_catalog.hpp>
#include <kin/runtime/game_info.hpp>
#include <kin/scene/scene_manager.hpp>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace kin {

class AssetServer;
class FileWatcher;
class Localization;

struct HeadlessOptions {
    bool enabled = false;
    // --render: render/present headless frames without enabling profiling.
    bool render = false;
    bool list_actions = false;
    bool print_game_info = false;
    bool profile_render = false;
    bool profile = false;
    bool profile_lines = false;
    i32 frames = 0;
    // Seed for the run's root RNG key (--seed). Threaded into SceneContext::rng.
    u64 seed = 0;
    // Destination for the JSON run report (--report). "-" means stdout. A
    // non-empty value also forces headless execution.
    std::string report_path;
    std::string profile_json_path;
    std::string profile_text_path;
    // --overdraw-view: start with the overdraw view on (Renderer2D::set_overdraw_view).
    bool overdraw_view = false;
    // --screenshot=PATH: the last frame saved as a PNG when the run ends.
    std::string screenshot_path;
    // Run the game as a long-lived command server (--server) instead of a fixed
    // headless run. server_mode is "driven" (default) or "realtime";
    // server_transport is "stdio" (default) or "http".
    bool server = false;
    std::string automation_record_path;
    std::string server_mode = "driven";
    std::string server_transport = "stdio";
    i32 server_port = 8080;
    // --inspect: played in its window as usual, and answering server commands
    // on stdin/stdout between frames, for a tool watching it (LiveInspector).
    bool inspect = false;
    // --services=offline: kin's offline platform services, whatever the game
    // asks for (no Steam: a run from an editor that must not sign in as whoever
    // runs it, or a build for no store tried as players get it), keeping what
    // they keep beside the saves; --services=memory: the same, keeping nothing.
    // Unset: the game's (Steam with a Steam app id). Services the game started
    // itself (SceneAppConfig::services) are used as they are.
    std::string services;
    std::string log_path;
    std::optional<LogLevel> log_level;
    std::optional<LogFormat> log_format;
    bool invalid_log_option = false;
    // --max-fps N: caps a windowed run's frame rate, over the game's own setting
    // (0: uncapped).
    std::optional<f32> max_fps;
    // Render probe (--probe-render[=PATH]): look for spikes and flicker in every
    // rendered frame and write a kin.render_probe/1 report to PATH ("-" or no
    // PATH: stdout). --probe-fail fails the run when the probe finds anything;
    // --probe-tile=N sets the tile size. Each forces a headless run that renders.
    // Needs a build with KIN_ENABLE_RENDER_PROBE.
    std::string probe_render_path;
    bool probe_fail = false;
    i32 probe_tile_size = 0;
    // Determinism check (--check-determinism[=PATH]): instead of playing, run the
    // game three times in lockstep (twice alike, once with one job worker) and
    // report the first frame and the entities and components where their states
    // differ, as kin.determinism/1 JSON to PATH ("-" or no PATH: stdout). Needs a
    // build with KIN_ENABLE_DETERMINISM_CHECK.
    bool check_determinism = false;
    std::string determinism_path;
    // --state-lockstep: the runs the check starts. After each update, print the
    // state's hash and wait for a command on standard input.
    bool state_lockstep = false;
    // --locale=TAG: the language to show (Localization::set_locale), over the
    // game's choice; --pseudo-locale is --locale=en-XA. Headless and server runs
    // without it show the base language, so they stay the same on every machine.
    std::string locale;
    // --fail-on-missing-text: fail the run if any text was looked up by a key
    // the shown language (and its fallbacks) lacks.
    bool fail_on_missing_text = false;
    // --fail-on-text-overflow: fail the run if any ui2 widget's text did not
    // fit its bounds (Label, Button, Toggle, ...: those that report overflow).
    // The run report lists them under ui_overflow either way. With
    // --pseudo-locale it finds layouts too tight for longer languages.
    bool fail_on_text_overflow = false;
    // The command line as given, program first (the check runs it again).
    std::vector<std::string> args;
    bool development = false;
};

struct SceneAppConfig {
    WindowedAppConfig window;
    HeadlessOptions headless;
    const GameInfo* game = nullptr;
    std::ostream* game_info_output = nullptr;
    std::ostream* action_output = nullptr;
    // When set, the JSON run report is written here instead of opening the file
    // named by headless.report_path. Mainly for tests.
    std::ostream* report_output = nullptr;
    std::ostream* profile_json_output = nullptr;
    std::ostream* profile_text_output = nullptr;
    // When set, the render probe runs and its report is written here instead of
    // to headless.probe_render_path. Mainly for tests.
    std::ostream* probe_output = nullptr;
    // When set, the determinism check's report is written here instead of to
    // headless.determinism_path. Mainly for tests.
    std::ostream* determinism_output = nullptr;
    bool render_headless = false;
    // Optional factory enabling sim.reset in server mode: repopulates the scene
    // stack for a fresh episode. The same factory should produce the initial
    // scenes the game pushes before calling run_scene_app.
    std::function<void(SceneManager&)> reset_scenes;
    // Optional async asset server. When set, run_scene_app pumps it once per
    // frame before scenes.update — draining to quiescence in headless mode (for
    // deterministic runs) and applying budgeted completions when windowed.
    AssetServer* asset_server = nullptr;
    // Optional watcher of the game's own data files (see FileWatcher). When set,
    // run_scene_app polls it once per frame before scenes.update, so changed files
    // reload between frames; never in headless or server runs, which stay
    // deterministic.
    FileWatcher* file_watcher = nullptr;
    // Optional translations. When set, run_scene_app makes them the active
    // localization (kin::tr, retained ui2 text, dialogue, scripts), applies
    // --locale, keeps ui2's direction (ui2::set_ui_direction) that of the
    // language shown, and lists missing text in the run report.
    Localization* localization = nullptr;
    // Where a windowed run keeps the GPU pipelines it made, to make them while
    // the next run loads (Renderer2D::pipeline_record). Unset: the user data
    // folder, kin/<the window title>/pipelines.txt. Empty: not kept.
    std::optional<std::filesystem::path> pipeline_record_path{};
    // Expose one Renderer3D through SceneContext for normal/headless/server
    // runs. Opt-in: 2D games allocate no 3D renderer. Requires experimental 3D.
    bool rendering_3d = false;
    // Store or platform services (kin/platform/services.hpp) run_scene_app
    // starts itself: Steam when services_config (unset: the game info's
    // steam_app_id) names an app id and Steam answers, else the offline
    // backend. Headless, server and determinism runs
    // get the offline backend, in memory, whatever this says. When Steam starts
    // the game again itself, run_scene_app returns 0 at once.
    std::optional<ServicesConfig> services_config{};
    // Or services the game started: borrowed, used as they are.
    PlatformServices* services = nullptr;
    // The game's achievements, stats and leaderboards (content/services.kinservices):
    // its services asked by the game's ids, each turned into the store's
    // (catalog_services). Null: the ids go to the store as they are.
    const ServicesCatalog* services_catalog = nullptr;
    // Show the language the player chose for the game on the platform, when
    // the localization has it and --locale does not say otherwise. Turn off
    // when the game restores the player's own saved choice.
    bool platform_language = true;
    // On a handheld, show the platform's on-screen keyboard while a text field
    // takes text (Window::set_text_input_enabled), over its area.
    bool platform_keyboard = true;
};

HeadlessOptions parse_headless_options(int argc, char** argv);
// The platform services run_scene_app starts for `config` (when it gives none
// of its own): its services_config, else the game info's id and Steam app id;
// offline and in memory for headless, server and determinism runs; offline as
// --services asks.
ServicesConfig scene_app_services_config(const SceneAppConfig& config);

void write_available_actions(std::ostream& out, const std::vector<AvailableInputAction>& actions);

// Owns scenes, copied configuration and game metadata across asynchronous
// frames. Optional keep_alive retains game-owned services referenced by config
// or callbacks; raw service/output pointers otherwise remain borrowed.
class SceneAppSession {
public:
    SceneAppSession(SceneAppConfig config, std::unique_ptr<SceneManager> scenes, std::shared_ptr<void> keep_alive = {});
    ~SceneAppSession();
    SceneAppSession(const SceneAppSession&) = delete;
    SceneAppSession& operator=(const SceneAppSession&) = delete;
    bool step(f32 elapsed_seconds);
    int run();
    int finish();
    int exit_code() const;
    bool finished() const;
    SceneManager& scenes();
    WindowedAppSession* windowed();

private:
    SceneAppSession(SceneAppConfig config, SceneManager& borrowed);
    friend int run_scene_app(const SceneAppConfig&, SceneManager&);
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

// Runs the scene app and returns a process exit code: 0 on success, 1 if a
// scene reported a failure via SceneContext::report, or the game stopped on an
// error that escaped a frame (a lost GPU device: a driver reset or update), or
// could not start (its window or renderer could not be made, or a windowed game
// with rendering_3d got no 3D renderer: no Vulkan driver). Those are logged
// and put in the run report, and a shipping build (KIN_SHIPPING) with a window
// also tells the player in a message box (show_error_dialog). Errors nothing
// catches are logged before the process ends (install_terminate_logging).
int run_scene_app(const SceneAppConfig& config, SceneManager& scenes);

// Owned entry point. Native runs synchronously. Browser transfers the session
// to requestAnimationFrame and returns after initialization; no stack-owned
// configuration, game metadata or scene manager escapes into the callback.
int run_scene_app(SceneAppConfig config, std::unique_ptr<SceneManager> scenes, std::shared_ptr<void> keep_alive = {});

} // namespace kin
