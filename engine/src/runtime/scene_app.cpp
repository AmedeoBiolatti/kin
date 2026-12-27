#include <kin/platform/window.hpp>
#include <kin/runtime/scene_app.hpp>
#include "eval_telemetry.hpp"
#include "audit_trace.hpp"
#ifdef KIN_EXPERIMENTAL_3D
#include <kin/render3d/renderer3d.hpp>
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <optional>
#include <sstream>
#include <kin/assets/file_watcher.hpp>
#include <kin/l10n/localization.hpp>
#include <kin/core/json.hpp>
#include <kin/core/profile.hpp>
#include <kin/core/rng.hpp>
#include <kin/platform/error_dialog.hpp>
#include <kin/platform/log.hpp>
#include <kin/platform/user_data.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <kin/runtime/debug_overlay.hpp>
#ifdef KIN_ENABLE_RENDER_PROBE
#include <kin/runtime/render_probe.hpp>
#endif
#include <kin/runtime/run_report.hpp>
#if KIN_ENABLE_SCENE_SERVER
#include <kin/runtime/scene_server.hpp>
#endif
#include <kin/ui2/context.hpp>
#include <kin/ui2/geometry.hpp>
#include <kin/ui2/text.hpp>
#ifdef KIN_ENABLE_DETERMINISM_CHECK
#include <kin/runtime/state_hash.hpp>
#endif

#include "runtime_internal.hpp"
#include <string_view>

namespace kin {
namespace {

bool parse_i32(std::string_view text, i32& value) {
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto parsed = std::from_chars(begin, end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

using runtime_detail::parse_u64;

// Capture the scene while it is alive. The final status is known only after shutdown.
struct ReportSnapshot {
    std::ostringstream data;
    JsonWriter json{data};
};

void snapshot_run(JsonWriter& json, u64 seed, i32 frames, const SceneManager& scenes, const Localization* localization) {
    json.begin_object();
    json.field("schema", "kin.run_report/1");
    json.field("seed", seed);
    json.field("frames", frames);
    if (localization) {
        json.key("localization").begin_object();
        json.field("locale", localization->locale());
        json.key("missing_text").begin_array();
        for (const std::string& key : localization->missing_keys()) {
            json.value(key);
        }
        json.end_array();
        json.end_object();
    }
    if (ui2::collecting_overflows()) {
        json.key("ui_overflow").begin_array();
        for (const ui2::OverflowRecord& record : ui2::collected_overflows()) {
            json.begin_object();
            json.field("widget", record.widget);
            json.field("text", record.detail);
            json.field("width", static_cast<f64>(record.bounds.w));
            json.field("wanted_width", static_cast<f64>(record.wanted.x));
            json.field("height", static_cast<f64>(record.bounds.h));
            json.field("wanted_height", static_cast<f64>(record.wanted.y));
            json.field("frames", record.seen);
            json.end_object();
        }
        json.end_array();
    }
    json.key("scenes").begin_array();
    for (i32 i = 0; i < scenes.depth(); ++i) {
        const Scene* scene = scenes.at(i);
        if (!scene) {
            continue;
        }
        json.begin_object();
        json.field("name", scene->name());
        json.key("state").begin_object();
        scene->write_report(json);
        json.end_object();
        json.end_object();
    }
    json.end_array();
}

void write_bindings(std::ostream& out, const std::vector<InputBinding>& bindings) {
    if (bindings.empty()) {
        out << "unbound";
        return;
    }

    for (std::size_t i = 0; i < bindings.size(); ++i) {
        if (i > 0) {
            out << ", ";
        }
        out << binding_name(bindings[i]);
    }
}

// Where kin keeps this game's files (its log, its pipeline record): with its saves, under its id; under its window's
// title if it has none.
std::filesystem::path run_data_dir(std::string_view title) {
    std::string folder = user_data_game_id();
    if (folder.empty()) {
        for (const char c : title) {
            folder += std::isalnum(static_cast<unsigned char>(c))
                          ? static_cast<char>(std::tolower(static_cast<unsigned char>(c)))
                          : '-';
        }
    }
    return game_data_dir(folder.empty() ? std::string_view{"game"} : std::string_view{folder});
}

void configure_runtime_logging(const HeadlessOptions& options, std::string_view title) {
    reset_logger_config_from_environment();
    LoggerConfig config = logger_config();

    if (!options.log_path.empty()) {
        config.file_path = options.log_path;
    }
#if defined(KIN_SHIPPING) && !defined(__EMSCRIPTEN__)
    // Players have no console: this run's log, and the one before, go with the
    // game's saves, where a bug report can find them. (A browser has one; its
    // storage keeps saves only.)
    if (config.file_path.empty()) {
        const std::filesystem::path dir = run_data_dir(title);
        std::error_code error;
        std::filesystem::create_directories(dir, error);
        std::filesystem::rename(dir / "log.txt", dir / "log.previous.txt", error);
        std::filesystem::remove(dir / "log.older.txt", error);
        config.file_path = dir / "log.txt";
        config.max_file_bytes = 4u * 1024u * 1024u;
    }
#else
    (void)title;
#endif
    if (options.log_level) {
        config.min_level = *options.log_level;
    }
    if (options.log_format) {
        config.format = *options.log_format;
    }
    set_logger_config(std::move(config));

    if (options.invalid_log_option) {
        KIN_LOG_WARN("log", "invalid logging option, using default");
    }
}

} // namespace

namespace {

// Whether a run must not depend on the machine it runs on (headless, server and
// determinism runs): offline services in memory, the base language.
bool scene_app_machine_independent(const HeadlessOptions& headless) {
    return headless.enabled || headless.list_actions || headless.profile_render || headless.server ||
           headless.check_determinism || headless.state_lockstep || headless.print_game_info;
}

} // namespace

ServicesConfig scene_app_services_config(const SceneAppConfig& config) {
    // Without a config, the game info's: its id and Steam app id.
    ServicesConfig wanted = config.services_config.value_or(ServicesConfig{});
    if (config.game) {
        if (wanted.game_id.empty()) {
            wanted.game_id = config.game->id;
        }
        if (!config.services_config) {
            wanted.steam_app_id = config.game->steam_app_id;
        }
    }
    if (wanted.args.empty()) {
        wanted.args = config.headless.args;
    }
    if (scene_app_machine_independent(config.headless)) {
        wanted.offline_only = true;
        wanted.offline_in_memory = true;
    }
    // Asked for on the command line: offline, kept or not.
    if (config.headless.services == "offline" || config.headless.services == "memory") {
        wanted.offline_only = true;
        wanted.offline_in_memory = wanted.offline_in_memory || config.headless.services == "memory";
    } else if (!config.headless.services.empty()) {
        KIN_LOG_WARN_F("services", "unknown --services, the game's are used",
                       (LogFields{{.name = "services", .value = config.headless.services},
                                  {.name = "known", .value = "offline, memory"}}));
    }
    return wanted;
}

HeadlessOptions parse_headless_options(int argc, char** argv) {
    HeadlessOptions options;
    bool invalid_log_option = false;
#if defined(KIN_SHIPPING) && defined(__EMSCRIPTEN__)
    argc = std::min(argc, 1); // the page's address gives the rest (web/shell.html): anyone's link to the game
#endif
    options.args.assign(argv, argv + argc);

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--headless") {
            options.enabled = true;
        } else if (arg == "--dev") {
            options.development = true;
        } else if (arg.starts_with("--automation-record=")) {
            options.automation_record_path = arg.substr(20);
            options.server = true;
        } else if (arg == "--automation-record" && i + 1 < argc) {
            options.automation_record_path = argv[++i];
            options.server = true;
        } else if (arg == "--render") {
            options.render = true;
        } else if (arg == "--list-actions") {
            options.enabled = true;
            options.list_actions = true;
        } else if (arg == "--game-info" || arg == "--list-info") {
            options.enabled = true;
            options.print_game_info = true;
        } else if (arg == "--overdraw-view") {
            options.overdraw_view = true;
        } else if (arg.starts_with("--screenshot=")) {
            options.screenshot_path = arg.substr(13);
        } else if (arg == "--profile-render") {
            options.enabled = true;
            options.profile_render = true;
        } else if (arg == "--profile") {
            options.profile = true;
        } else if (arg == "--profile-lines") {
            options.profile = true;
            options.profile_lines = true;
        } else if (arg.starts_with("--profile-json=")) {
            options.profile = true;
            options.profile_json_path = arg.substr(15);
        } else if (arg == "--profile-json" && i + 1 < argc) {
            options.profile = true;
            options.profile_json_path = argv[i + 1];
            ++i;
        } else if (arg.starts_with("--profile-text=")) {
            options.profile = true;
            options.profile_text_path = arg.substr(15);
        } else if (arg == "--profile-text" && i + 1 < argc) {
            options.profile = true;
            options.profile_text_path = argv[i + 1];
            ++i;
        } else if (arg.starts_with("--frames=")) {
            i32 frames = 0;
            if (parse_i32(arg.substr(9), frames)) {
                options.frames = frames;
            }
        } else if (arg == "--frames" && i + 1 < argc) {
            i32 frames = 0;
            if (parse_i32(argv[i + 1], frames)) {
                options.frames = frames;
                ++i;
            }
        } else if (arg.starts_with("--seed=")) {
            u64 seed = 0;
            if (parse_u64(arg.substr(7), seed)) {
                options.seed = seed;
            }
        } else if (arg == "--seed" && i + 1 < argc) {
            u64 seed = 0;
            if (parse_u64(argv[i + 1], seed)) {
                options.seed = seed;
                ++i;
            }
        } else if (arg.starts_with("--report=")) {
            options.enabled = true;
            options.report_path = arg.substr(9);
        } else if (arg == "--report" && i + 1 < argc) {
            options.enabled = true;
            options.report_path = argv[i + 1];
            ++i;
        } else if (arg == "--probe-render") {
            options.enabled = true;
            options.probe_render_path = "-";
        } else if (arg.starts_with("--probe-render=")) {
            options.enabled = true;
            options.probe_render_path = arg.substr(15);
        } else if (arg == "--probe-fail") {
            options.enabled = true;
            options.probe_fail = true;
        } else if (arg.starts_with("--probe-tile=")) {
            i32 tile = 0;
            if (parse_i32(arg.substr(13), tile) && tile > 0) {
                options.enabled = true;
                options.probe_tile_size = tile;
            }
        } else if (arg == "--check-determinism") {
            options.check_determinism = true;
        } else if (arg.starts_with("--check-determinism=")) {
            options.check_determinism = true;
            options.determinism_path = arg.substr(20);
        } else if (arg == "--state-lockstep") {
            options.enabled = true;
            options.state_lockstep = true;
        } else if (arg.starts_with("--locale=")) {
            options.locale = arg.substr(9);
        } else if (arg == "--locale" && i + 1 < argc) {
            options.locale = argv[i + 1];
            ++i;
        } else if (arg == "--pseudo-locale") {
            options.locale = std::string{Localization::pseudo_locale};
        } else if (arg == "--fail-on-missing-text") {
            options.fail_on_missing_text = true;
        } else if (arg == "--fail-on-text-overflow") {
            options.fail_on_text_overflow = true;
        } else if (arg == "--server") {
            options.server = true;
        } else if (arg == "--inspect") {
            options.inspect = true;
        } else if (arg.starts_with("--services=")) {
            options.services = arg.substr(11);
        } else if (arg.starts_with("--server-mode=")) {
            options.server = true;
            options.server_mode = arg.substr(14);
        } else if (arg.starts_with("--server-transport=")) {
            options.server = true;
            options.server_transport = arg.substr(19);
        } else if (arg.starts_with("--port=")) {
            i32 port = 0;
            if (parse_i32(arg.substr(7), port)) {
                options.server_port = port;
            }
        } else if (arg.starts_with("--log=")) {
            options.log_path = arg.substr(6);
        } else if (arg == "--log" && i + 1 < argc) {
            options.log_path = argv[i + 1];
            ++i;
        } else if (arg.starts_with("--log-level=")) {
            LogLevel level{};
            if (parse_log_level(arg.substr(12), level)) {
                options.log_level = level;
            } else {
                invalid_log_option = true;
            }
        } else if (arg.starts_with("--max-fps=") || (arg == "--max-fps" && i + 1 < argc)) {
            const std::string text = arg == "--max-fps" ? std::string(argv[++i]) : std::string(arg.substr(10));
            char* end = nullptr;
            const f32 fps = std::strtof(text.c_str(), &end);
            if (end != text.c_str() && *end == '\0' && fps >= 0.0f) {
                options.max_fps = fps;
            }
        } else if (arg == "--log-level" && i + 1 < argc) {
            LogLevel level{};
            if (parse_log_level(argv[i + 1], level)) {
                options.log_level = level;
            } else {
                invalid_log_option = true;
            }
            ++i;
        } else if (arg.starts_with("--log-format=")) {
            LogFormat format{};
            if (parse_log_format(arg.substr(13), format)) {
                options.log_format = format;
            } else {
                invalid_log_option = true;
            }
        } else if (arg == "--log-format" && i + 1 < argc) {
            LogFormat format{};
            if (parse_log_format(argv[i + 1], format)) {
                options.log_format = format;
            } else {
                invalid_log_option = true;
            }
            ++i;
        }
    }

    options.invalid_log_option = invalid_log_option;
    return options;
}

void write_available_actions(std::ostream& out, const std::vector<AvailableInputAction>& actions) {
    out << "actions\n";
    for (const AvailableInputAction& action : actions) {
        out << "- " << action.name;
        if (!action.label.empty() && action.label != action.name) {
            out << ": " << action.label;
        }
        out << " [";
        write_bindings(out, action.bindings);
        out << "]";
        if (!action.description.empty()) {
            out << " - " << action.description;
        }
        out << '\n';
    }
}

void write_profile_row(std::ostream& out, const RuntimeDebugOverlay& overlay, std::string_view name) {
    const DebugTimingStats stats = overlay.stats(name);
    if (stats.last_ms == 0.0 && stats.median_ms == 0.0 && stats.p99_ms == 0.0) {
        return;
    }
    out << std::left << std::setw(30) << name
        << " last=" << std::right << std::setw(7) << std::fixed << std::setprecision(3) << stats.last_ms
        << " median=" << std::setw(7) << stats.median_ms
        << " p99=" << std::setw(7) << stats.p99_ms
        << " ms\n";
}

void write_render_profile_report(std::ostream& out, const RuntimeDebugOverlay& overlay, i32 frames) {
    out << "render profile";
    if (frames > 0) {
        out << " (" << frames << " frames)";
    }
    out << '\n';

    constexpr std::array rows = {
        std::string_view{"update"},
        std::string_view{"frame.update_total"},
        std::string_view{"frame.update_steps"},
        std::string_view{"app.raw_frame"},
        std::string_view{"app.clamped_frame"},
        std::string_view{"app.accumulator_before"},
        std::string_view{"app.accumulator_after"},
        std::string_view{"app.hit_max_steps"},
        std::string_view{"app.pacing_wait"},
        std::string_view{"render.scene"},
        std::string_view{"render3d.cpu"},
        std::string_view{"render.scene.camera"},
        std::string_view{"render.scene.view"},
        std::string_view{"render.scene.queue_reset"},
        std::string_view{"render.scene.propagate_transforms"},
        std::string_view{"render.scene.static_rebuild"},
        std::string_view{"render.scene.collect_dynamic"},
        std::string_view{"render.scene.collect_world"},
        std::string_view{"render.scene.count_unculled"},
        std::string_view{"render.scene.sort_dynamic"},
        std::string_view{"render.scene.flush_world"},
        std::string_view{"render.scene.ecs_ui"},
        std::string_view{"present"},
        std::string_view{"present.flush"},
        std::string_view{"present.backend"},
        std::string_view{"gpu.wait"},
        std::string_view{"gpu.frame"},
        std::string_view{"frame.render_total"},
        std::string_view{"frame.unaccounted"},
        std::string_view{"frame"},
    };
    for (std::string_view row : rows) {
        write_profile_row(out, overlay, row);
    }
}

struct SceneAppSession::Impl {
    std::shared_ptr<void> keep_alive;
    SceneAppConfig config;
    struct LocalizationReset {
        Localization* prior = active_localization();
        Localization* installed = nullptr;
        bool restore = false;
        ~LocalizationReset() {
            if (restore && installed && active_localization() == installed)
                set_active_localization(prior);
        }
    } localization_reset;
    struct GameIdReset {
        std::string prior;
        std::string installed;
        void restore() {
            if (!installed.empty() && user_data_game_id() == installed)
                set_user_data_game_id(std::move(prior));
            installed.clear();
        }
        ~GameIdReset() { restore(); }
    } game_id_reset;
    // The platform's services (started here from services_config, or the game's).
    std::unique_ptr<PlatformServices> owned_services;
    std::unique_ptr<PlatformServices> catalog_wrapper; // over them, by the game's ids (gone first)
    PlatformServices* services = nullptr;
    struct ServicesReset {
        PlatformServices* prior = active_services();
        PlatformServices* installed = nullptr;
        ~ServicesReset() {
            if (installed && active_services() == installed)
                set_active_services(prior);
        }
    } services_reset;
    bool services_pumped = false; // this frame's services->update() ran
    bool keyboard_shown = false;  // the platform's on-screen keyboard, for the window's text input
    std::optional<GameInfo> game;
    std::string title;
    std::unique_ptr<SceneManager> owned_scenes;
    SceneManager& scenes;
    WindowedAppConfig window;
    RuntimeDebugOverlay debug_overlay;
#if KIN_ENABLE_RUNTIME_PROFILING
    ProfileSession profile_session;
    struct ProfileReset {
        ProfileSession* session = nullptr;
        ~ProfileReset() {
            if (session && current_profile_session() == session)
                set_current_profile_session(nullptr);
        }
    } profile_reset;
#endif
    bool profile_enabled = false;
    RunReport run_report;
    bool probe_requested = false;
#ifdef KIN_ENABLE_RENDER_PROBE
    std::optional<RenderProbe> probe;
    std::unique_ptr<audit::Trace> assessment;
    std::vector<u8> probe_pixels;
    DrawTrace draw_trace;
    struct ActiveTraceReset {
        bool armed = false;
        ~ActiveTraceReset() {
            if (armed) {
                set_active_draw_trace(nullptr);
            }
        }
    } active_trace_reset;
#endif
#ifdef KIN_ENABLE_DETERMINISM_CHECK
    StateCoverage lockstep_coverage;
#endif
    u64 seen_l10n_generation = 0;
    std::function<void()> sync_ui_direction;
    struct OverflowCollection {
        bool on = false;
        ~OverflowCollection() {
            if (on) {
                ui2::collect_overflows(false);
            }
        }
    } overflow_collection;
    RngKey root_key{};
    bool want_report = false;
    std::optional<ReportSnapshot> report_snapshot;
    i32 frames_run = 0;
    // Updates the scenes ran (SceneContext::step): frames held by a paused inspector are not counted.
    u64 updates_run = 0;
    detail::EvalTelemetry eval_telemetry;
    std::vector<i32> capture_frames;
    i64 eval_frame = 0;
    std::chrono::steady_clock::time_point eval_previous{};
    bool log_frame_stats = false;
    i32 logged_frames = 0;
    i32 windowed_frame_limit = 0;
    i32 frames_rendered = 0;
    std::filesystem::path pipeline_file;
    bool pipelines_prewarmed = false;
#ifdef KIN_EXPERIMENTAL_3D
    std::unique_ptr<Renderer3D> renderer3d;
#endif
    Renderer3D* scene_renderer3d = nullptr;
    std::function<void(FrameContext&)> user_shutdown;
    std::chrono::steady_clock::time_point frame_start{};
    u64 gpu_frames_sampled = 0;
    bool frame_prepared = false;
    f64 frame_update_total_ms = 0;
    i32 frame_update_steps = 0;
    std::function<void(FrameContext&)> prepare_frame;
    std::function<SceneContext(FrameContext&)> make_scene_context;
#if KIN_ENABLE_SCENE_SERVER
    // --inspect: the tool's requests, answered between frames.
    std::unique_ptr<LiveInspector> inspector;
    std::unique_ptr<ServerContext> inspector_context;
#endif
    bool finished = false;
    int result = 0;
    // Destroy the driver first, while every field its shutdown needs still lives.
    std::unique_ptr<WindowedAppSession> driver;

    static SceneManager& require_scenes(SceneManager* value) {
        if (!value)
            throw std::invalid_argument("SceneAppSession requires scenes");
        return *value;
    }
    Impl(SceneAppConfig requested, std::unique_ptr<SceneManager> owned, SceneManager* borrowed,
         std::shared_ptr<void> resources)
        : keep_alive(std::move(resources)), config(std::move(requested)), title(config.window.title),
          owned_scenes(std::move(owned)), scenes(require_scenes(owned_scenes ? owned_scenes.get() : borrowed)) {
        localization_reset.restore = owned_scenes != nullptr;
        config.window.title = title;
        if (config.game) {
            game.emplace(*config.game);
            config.game = &*game;
            // Input profiles and other per-game files go under its id.
            if (!game->id.empty()) {
                game_id_reset.prior = user_data_game_id();
                game_id_reset.installed = game->id;
                set_user_data_game_id(game->id);
            }
        }
        if (const auto code = dispatch()) {
            game_id_reset.restore();
            result = *code;
            finished = true;
            return;
        }
        try {
            initialize();
        } catch (const std::exception& error) {
            stop_on_error(error.what(), title + " could not start.");
            try {
                finish(); // (the report, when one was asked for)
            } catch (...) {
            }
            finished = true;
            result = 1;
            return;
        }
        if (!can_draw_3d()) {
            finish();
            result = 1;
        }
    }

    // A game that stops on an error, or cannot start: said in the log and the run report, and in a build for players
    // that has a window, in a message box too, since a player sees neither the console nor the log.
    void stop_on_error(const std::string& details, const std::string& message) {
        KIN_LOG_ERROR_F("runtime", message, (LogFields{{.name = "error", .value = details}}));
        run_report.fail(message + " " + details);
#if defined(KIN_SHIPPING) && !defined(__EMSCRIPTEN__)
        if (window.mode != AppMode::Headless) {
            std::string text = message + "\n\n" + details;
            if (const std::filesystem::path log = logger_config().file_path; !log.empty()) {
                text += "\n\nThe log: " + log.string();
            }
            show_error_dialog(title, text, driver ? &driver->window() : nullptr);
        }
#endif
    }

    // A windowed game that asks for 3D (SceneAppConfig::rendering_3d) and gets no 3D renderer (no Vulkan driver, a
    // device too old) stops before its first frame, saying why, instead of running with nothing drawn. Headless runs
    // go on: they may not draw at all.
    bool can_draw_3d() {
#ifdef KIN_EXPERIMENTAL_3D
        if (!config.rendering_3d || window.mode == AppMode::Headless || !driver) {
            return true;
        }
        renderer3d = std::make_unique<Renderer3D>(driver->renderer());
        scene_renderer3d = renderer3d.get();
        if (renderer3d->available()) {
            if (renderer3d->capabilities().software) {
                KIN_LOG_WARN("runtime",
                             "3D is drawn by a software Vulkan driver, not a graphics card: it will be slow");
            }
            return true;
        }
        std::string why = gpu_backend_error();
        if (why.empty()) {
            why = "the renderer in use (" + std::string{driver->renderer().backend_name()} + ") does not draw 3D";
        }
        stop_on_error(why, title + " needs a graphics card and driver that support Vulkan, and none could be used. "
                                   "Installing the graphics card's latest driver may help.");
        return false;
#else
        return true;
#endif
    }

    // An error that escaped a frame (a lost GPU device: a driver reset or update): the game stops, saying why.
    int stop_after_error(const std::string& details) {
        stop_on_error(details, title + " stopped because of an error.");
        try {
            finish();
        } catch (const std::exception& error) {
            KIN_LOG_WARN_F("runtime", "shutdown after an error failed",
                           (LogFields{{.name = "error", .value = error.what()}}));
        } catch (...) {
            KIN_LOG_WARN("runtime", "shutdown after an error failed");
        }
        finished = true;
        result = 1;
        return result;
    }
    ~Impl() {
        try {
            finish();
        } catch (const std::exception& error) {
            KIN_LOG_ERROR("runtime", error.what());
        } catch (...) {
            KIN_LOG_ERROR("runtime", "scene session shutdown failed");
        }
    }
    // Starts SceneAppConfig::services_config (offline and in memory for runs
    // that must not depend on the machine), or takes the game's services.
    // A value: the run is over (the platform starts the game again).
    std::optional<int> start_services() {
        const bool machine_independent = scene_app_machine_independent(config.headless);
        services = config.services;
        if (!services) {
            const ServicesConfig wanted = scene_app_services_config(config);
            ServicesStart started = ServicesStart::Offline;
            owned_services = start_platform_services(wanted, &started);
            if (started == ServicesStart::Restarting) {
                return 0;
            }
            services = owned_services.get();
        }
        if (!services) {
            return std::nullopt;
        }
        if (config.services_catalog) {
            catalog_wrapper = catalog_services(*services, *config.services_catalog);
            services = catalog_wrapper.get();
        }
        set_active_services(services);
        services_reset.installed = services;
        if (config.localization && config.platform_language && config.headless.locale.empty() &&
            !machine_independent) {
            if (const std::string language = services->language(); !language.empty()) {
                std::vector<std::string> available;
                for (const LanguageInfo& info : config.localization->languages()) {
                    available.push_back(info.locale);
                }
                const std::vector<std::string> wanted{language};
                if (const std::string match = match_locale(wanted, available); !match.empty()) {
                    config.localization->set_locale(match);
                    KIN_LOG_INFO_F("runtime", "platform language",
                                   (LogFields{{.name = "language", .value = language},
                                              {.name = "locale", .value = config.localization->locale()}}));
                }
            }
        }
        return std::nullopt;
    }

    // The platform's on-screen keyboard follows the window's text input.
    void follow_text_input(Window& window) {
        if (!services || !config.platform_keyboard) {
            return;
        }
        const bool typing = window.text_input_enabled();
        if (typing && !keyboard_shown && services->handheld()) {
            keyboard_shown = services->show_keyboard(KeyboardMode::SingleLine, window.text_input_area());
        } else if (!typing && keyboard_shown) {
            services->hide_keyboard();
            keyboard_shown = false;
        }
    }

    std::optional<int> dispatch() {

        configure_runtime_logging(config.headless, title);
        install_terminate_logging();
#ifndef KIN_EXPERIMENTAL_3D
        if (config.rendering_3d) {
            KIN_LOG_ERROR("runtime", "3D rendering requested in a 2D-only build");
            return 1;
        }
#endif
#if !KIN_ENABLE_RUNTIME_ASSETS
        if (config.asset_server || config.file_watcher) {
            KIN_LOG_ERROR("runtime", "Asset pumping and watching require KIN_ENABLE_RUNTIME_ASSETS");
            return 1;
        }
#endif
#if !KIN_ENABLE_IMAGE_IO
        if (!config.headless.screenshot_path.empty()) {
            KIN_LOG_ERROR("runtime", "Screenshots require KIN_ENABLE_IMAGE_IO");
            return 1;
        }
#endif
#if !KIN_ENABLE_RUNTIME_PROFILING
        if (config.headless.profile || config.headless.profile_render || config.headless.profile_lines ||
            config.profile_json_output || config.profile_text_output || !config.headless.profile_json_path.empty() ||
            !config.headless.profile_text_path.empty()) {
            KIN_LOG_ERROR("runtime", "Runtime profiles require KIN_ENABLE_RUNTIME_PROFILING");
            return 1;
        }
#endif
#ifndef KIN_ENABLE_PROFILING
        if (config.headless.profile_lines) {
            KIN_LOG_ERROR("runtime", "--profile-lines requires a build with KIN_ENABLE_PROFILING enabled");
            return 1;
        }
#endif
        KIN_LOG_INFO_F("runtime", "scene app starting",
                       (LogFields{
                           {.name = "title", .value = std::string{config.window.title}},
                           {.name = "headless", .value = config.headless.enabled ? "true" : "false"},
                           {.name = "server", .value = config.headless.server ? "true" : "false"},
                           {.name = "frames", .value = std::to_string(config.headless.frames)},
                           {.name = "seed", .value = std::to_string(config.headless.seed)},
                       }));

        if (config.localization) {
            Localization& l10n = *config.localization;
            set_active_localization(&l10n);
            localization_reset.installed = &l10n;
            const bool headless_run = config.headless.enabled || config.headless.list_actions ||
                                      config.headless.profile_render || config.headless.server ||
                                      config.headless.check_determinism;
            if (!config.headless.locale.empty()) {
                l10n.set_locale(config.headless.locale);
            } else if (headless_run) {
                l10n.set_locale(l10n.base_locale());
            }
            KIN_LOG_INFO_F("runtime", "locale", (LogFields{{.name = "locale", .value = l10n.locale()}}));
        }

        if (const std::optional<int> code = start_services()) {
            return code;
        }

        if (config.headless.check_determinism && !config.headless.state_lockstep) {
#ifdef KIN_ENABLE_DETERMINISM_CHECK
            return runtime_detail::run_determinism_check(config);
#else
            KIN_LOG_ERROR("runtime",
                          "determinism check requested, but this build has KIN_ENABLE_DETERMINISM_CHECK off");
            return 1;
#endif
        }

        if (config.headless.server) {
#ifndef KIN_ENABLE_AGENT_SERVER
            KIN_LOG_ERROR("runtime", "agent server requested, but this build has KIN_ENABLE_AGENT_SERVER off");
            return 1;
#else
            ServerConfig server{
                .window = config.window,
                .transport = parse_server_transport(config.headless.server_transport),
                .mode = parse_server_mode(config.headless.server_mode),
                .seed = config.headless.seed,
                .port = static_cast<u16>(config.headless.server_port),
                .render = config.render_headless || config.headless.render,
                .game = config.game,
                .reset_scenes = config.reset_scenes,
                .asset_server = config.asset_server,
                .rendering_3d = config.rendering_3d,
                .automation_record_path = config.headless.automation_record_path,
                .development = config.headless.development,
            };
            return run_scene_server(server, scenes);
#endif
        }

        if (config.headless.print_game_info) {
            std::ostream& out = config.game_info_output ? *config.game_info_output : std::cout;
            if (config.game) {
                write_game_info(out, *config.game);
            } else {
                GameInfo fallback;
                fallback.title = std::string(config.window.title);
                fallback.window = {
                    .width = config.window.width,
                    .height = config.window.height,
                    .logical_width = config.window.logical_width,
                    .logical_height = config.window.logical_height,
                    .integer_scale = config.window.integer_scale,
                    .resizable = config.window.resizable,
                    .borderless = config.window.borderless,
                };
                fallback.input_map = config.window.input_map;
                write_game_info(out, fallback);
            }
            return 0;
        }

        return std::nullopt;
    }

    static f64 ms_since(std::chrono::steady_clock::time_point start) {
        const auto end = std::chrono::steady_clock::now();
        return std::chrono::duration<f64, std::milli>(end - start).count();
    }
    static u64 ns_since(std::chrono::steady_clock::time_point start) {
        const auto end = std::chrono::steady_clock::now();
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
    }
    void record_profile(std::string_view name, std::string_view category, std::chrono::steady_clock::time_point start,
                        std::source_location location = std::source_location::current()) {
#if KIN_ENABLE_RUNTIME_PROFILING
        if (profile_enabled) {
            profile_session.record(name, category, ns_since(start), location);
        }
#endif
    }
    void record_profile_value(std::string_view name, std::string_view category, f64 ms,
                              std::source_location location = std::source_location::current()) {
#if KIN_ENABLE_RUNTIME_PROFILING
        if (profile_enabled) {
            profile_session.record(name, category, static_cast<u64>(std::max(0.0, ms) * 1'000'000.0), location);
        }
#endif
    }

    void select_captures(std::string_view frames) {
        for (;;) {
            const auto comma = frames.find(',');
            i32 frame;
            if (!parse_i32(frames.substr(0, comma), frame) || frame < 1 || frame > window.max_frames ||
                (!capture_frames.empty() && frame <= capture_frames.back()))
                throw std::invalid_argument("KIN_EVAL_CAPTURE_FRAMES needs increasing frame numbers within the run");
            capture_frames.push_back(frame);
            if (comma == std::string_view::npos)
                break;
            frames.remove_prefix(comma + 1);
        }
        std::reverse(capture_frames.begin(), capture_frames.end());
    }

#ifdef KIN_ENABLE_RENDER_PROBE
    void audit_input(FrameContext& ctx) {
        auto& trace = *assessment;
        // One tap every other frame, starting after the first layout.
        const auto step = std::size_t(trace.frame / 2);
        const bool down = trace.frame % 2 == 0;
        const auto& route = trace.input;
        if (route == "controller") {
            constexpr GamepadButton buttons[] = {GamepadButton::Start, GamepadButton::DPadDown, GamepadButton::DPadRight,
                                                 GamepadButton::DPadUp, GamepadButton::DPadLeft, GamepadButton::B};
            GamepadState pad{.connected = true};
            if (down && step <= std::size(buttons))
                pad.set_button(buttons[step - 1], true);
            ctx.input.set_player_gamepad(0, pad);
            ctx.input.set_gamepad(pad);
        } else if (route == "scroll") {
            const auto size = ctx.renderer.output_size();
            ctx.input.set_mouse_pos({f32(size.x) * .5f, f32(size.y) * .5f});
            ctx.input.set_mouse_wheel_y(down ? (trace.frame <= trace.frames / 2 ? -2.f : 2.f) : 0.f);
        } else if (step > 0) {
            Key key = Key::Tab;
            if (route == "dialog")
                key = step == 1 ? Key::Enter : step == 3 ? Key::Escape : Key::Tab;
            if (down)
                ctx.input.set_key_pressed(key);
            else
                ctx.input.set_key_released(key);
        }
        trace.emit("input", [&](JsonWriter& j) { j.field("route", route); });
    }
#endif

    void initialize() {
        window = config.window;
        if (config.headless.max_fps) {
            window.max_fps = *config.headless.max_fps;
        }
        if (config.headless.frames > 0 || config.headless.profile) {
            window.unseen_max_fps = 0.0f; // a measured run, whatever covers its window
        }
        // --profile measures the run as it is: windowed unless --headless (which
        // then defaults to a 600-frame pass). --profile-render is always a pass.
        if (config.headless.enabled || config.headless.list_actions || config.headless.profile_render) {
            window.mode = AppMode::Headless;
            window.hidden = true;
            window.max_frames = config.headless.frames > 0
                                    ? config.headless.frames
                                    : ((config.headless.profile_render || config.headless.profile) ? 600 : 1);
            if (const char* frames = std::getenv("KIN_EVAL_CAPTURE_FRAMES"); frames && *frames) {
                if (eval_telemetry)
                    throw std::invalid_argument("Run evaluation captures separately from timing measurements");
                select_captures(frames);
            }
        }
        if (config.headless.inspect) {
#if KIN_ENABLE_SCENE_SERVER
            if (window.mode == AppMode::Headless) {
                KIN_LOG_WARN("runtime", "--inspect watches a game in its window; a headless run ignores it");
            } else {
                inspector = std::make_unique<LiveInspector>(std::cin, std::cout);
            }
#else
            KIN_LOG_WARN("runtime", "--inspect requested, but this build has no scene server (KIN_ENABLE_SCENE_SERVER)");
#endif
        }
#if !KIN_ENABLE_DEVELOPMENT
        if (config.headless.development) {
            KIN_LOG_WARN("runtime",
                         "--dev requested, but this build has no development sessions (KIN_ENABLE_DEVELOPMENT)");
        }
#endif

#if KIN_ENABLE_RUNTIME_PROFILING

        profile_enabled = config.headless.profile || config.profile_json_output || config.profile_text_output ||
                          !config.headless.profile_json_path.empty() || !config.headless.profile_text_path.empty();
        if (profile_enabled) {
            profile_session.start(std::string{config.window.title});
            if (config.headless.profile_lines) {
                set_current_profile_session(&profile_session);
                profile_reset.session = &profile_session;
            }
        }
#else
        profile_enabled = false;
#endif

        probe_requested = config.probe_output != nullptr || !config.headless.probe_render_path.empty() ||
                          config.headless.probe_fail || config.headless.probe_tile_size > 0;
#ifdef KIN_ENABLE_RENDER_PROBE

        // Records who draws what, so probe events can name their culprits.

        if (probe_requested) {
            if (const char* checks = std::getenv("KIN_AUDIT_TRACE"); checks && *checks && config.headless.enabled) {
                assessment = std::make_unique<audit::Trace>(checks, config.headless.frames);
                if (const char* size = std::getenv("KIN_AUDIT_SIZE")) {
                    std::string_view dimensions{size};
                    const auto split = dimensions.find('x');
                    if (split == dimensions.npos || !parse_i32(dimensions.substr(0, split), window.width) ||
                        !parse_i32(dimensions.substr(split + 1), window.height) || window.width < 1 || window.height < 1)
                        throw std::invalid_argument("invalid audit size");
                }
            }
            RenderProbeConfig probe_config;
            if (config.headless.probe_tile_size > 0) {
                probe_config.tile_size = config.headless.probe_tile_size;
            }
            probe.emplace(probe_config);
            probe->set_draw_trace(&draw_trace);
            set_active_draw_trace(&draw_trace);
            active_trace_reset.armed = true;
        }
#else
        if (probe_requested) {
            KIN_LOG_WARN("runtime", "render probe requested, but this build has KIN_ENABLE_RENDER_PROBE off");
        }
#endif
        // The UI reads the way the shown language does (ui2::set_ui_direction),
        // checked whenever the localization changes.

        sync_ui_direction = [this] {
            if (config.localization && config.localization->generation() != seen_l10n_generation) {
                seen_l10n_generation = config.localization->generation();
                ui2::set_ui_direction(config.localization->direction());
                ui2::set_text_language(config.localization->formatting_locale());
            }
        };
        // Widgets whose text does not fit, for the report (and --fail-on-text-overflow).

        if (config.report_output || !config.headless.report_path.empty() || config.headless.fail_on_text_overflow) {
            ui2::clear_collected_overflows();
            ui2::collect_overflows(true);
            overflow_collection.on = true;
        }
        root_key = make_key(config.headless.seed);
        want_report = config.report_output != nullptr || !config.headless.report_path.empty();

        log_frame_stats = [] {
            const char* value = std::getenv("KIN_LOG_FRAME_STATS");
            return value && value[0] == '1';
        }();
        debug_overlay.set_recording_enabled(profile_enabled || config.headless.profile_render || log_frame_stats);

        windowed_frame_limit = window.mode == AppMode::Headless ? 0 : config.headless.frames;

        // Scene-owned textures must be destroyed while the renderer/device is still
        // alive. Capture the report first because the shutdown tears down the scene
        // stack before run_windowed_app destroys its backend.
        // The pipelines an earlier windowed run made, made again while this one
        // loads; this run's, kept for the next.

        if (window.mode == AppMode::Headless && eval_telemetry) {
            if (const auto* path = std::getenv("KIN_EVAL_PIPELINE_FILE"); path && *path)
                pipeline_file = path;
        } else if (window.mode != AppMode::Headless) {
            if (config.pipeline_record_path) {
                pipeline_file = *config.pipeline_record_path;
            } else {
                pipeline_file = run_data_dir(title) / "pipelines.txt";
            }
        }

        debug_overlay.options().overdraw_view = config.headless.overdraw_view;

        user_shutdown = std::move(window.shutdown);
        config.window.shutdown = {};
        window.shutdown = [this](FrameContext& frame) {
#ifdef KIN_ENABLE_DETERMINISM_CHECK
            if (config.headless.state_lockstep) {
                runtime_detail::state_lockstep_finish(lockstep_coverage);
            }
#endif
#ifdef KIN_ENABLE_RENDER_PROBE
            if (probe && config.headless.probe_fail && !probe->events().empty()) {
                const RenderProbeEvent& first = probe->events().front();
                std::ostringstream reason;
                reason << "render probe found " << probe->events().size()
                       << " event(s); first: " << render_probe_event_kind_name(first.kind) << " at frame "
                       << first.first_frame << " in " << first.rect.w << "x" << first.rect.h << "+" << first.rect.x
                       << "+" << first.rect.y;
                run_report.fail(reason.str());
            }
#endif
            if (config.headless.fail_on_text_overflow) {
                if (const auto overflows = ui2::collected_overflows(); !overflows.empty()) {
                    std::string reason = std::to_string(overflows.size()) + " text overflow(s):";
                    for (std::size_t i = 0; i < overflows.size() && i < 5; ++i) {
                        reason += " " + overflows[i].widget + " \"" + overflows[i].detail + "\"";
                    }
                    run_report.fail(std::move(reason));
                }
            }
            if (config.localization && config.headless.fail_on_missing_text) {
                if (const auto missing = config.localization->missing_keys(); !missing.empty()) {
                    std::string reason = "missing text in " + config.localization->locale() + ":";
                    for (const std::string& key : missing) {
                        reason += ' ';
                        reason += key;
                    }
                    run_report.fail(std::move(reason));
                }
            }
            if (!config.headless.screenshot_path.empty() && !frame.renderer.save_png(config.headless.screenshot_path)) {
                KIN_LOG_ERROR_F("runtime", "screenshot not saved",
                                (LogFields{{.name = "path", .value = config.headless.screenshot_path}}));
            }
            if (!pipeline_file.empty()) {
                std::error_code error;
                std::filesystem::create_directories(pipeline_file.parent_path(), error);
                std::ofstream out{pipeline_file};
                out << frame.renderer.pipeline_record();
            }
            std::exception_ptr user_error;
            if (want_report) {
                try {
                    snapshot_run(report_snapshot.emplace().json, config.headless.seed, frames_run, scenes,
                                 config.localization);
                } catch (...) {
                    // A scene's write_report can throw midway through a JSON object. Still run teardown
                    // and let finish_reports write a complete failure report after the scenes are gone.
                    report_snapshot.reset();
                    user_error = std::current_exception();
                }
            }
            try {
                if (user_shutdown)
                    user_shutdown(frame);
            } catch (...) {
                if (!user_error)
                    user_error = std::current_exception();
            }
            user_shutdown = {};
            SceneContext shutdown_ctx{
                .app = frame.app,
                .window = frame.window,
                .renderer = frame.renderer,
                .input = frame.input,
                .scenes = scenes,
                .dt = 0.0f,
                .alpha = 1.0f,
                .is_top = true,
                .debug_options = &debug_overlay.options(),
                .rng = root_key,
                .report = &run_report,
                .renderer3d = scene_renderer3d,
                .services = services,
                .development = config.headless.development,
            };
            try {
                scenes.shutdown(shutdown_ctx);
            } catch (...) {
                if (!user_error)
                    user_error = std::current_exception();
            }
#ifdef KIN_EXPERIMENTAL_3D
            renderer3d.reset();
#endif
            scene_renderer3d = nullptr;
            if (user_error)
                std::rethrow_exception(user_error);
        };

        frame_start = std::chrono::steady_clock::now();

        prepare_frame = [this](FrameContext& ctx) {
            if (frame_prepared) {
                return;
            }
            frame_start = std::chrono::steady_clock::now();
            frame_prepared = true;
            services_pumped = false;
            frame_update_total_ms = 0.0;
            frame_update_steps = 0;
            debug_overlay.begin_frame();
            ctx.renderer.reset_backend_stats();
#if KIN_ENABLE_DEBUG_OVERLAY
            if (ctx.input.frame_pressed(Key::F1)) {
                debug_overlay.toggle();
            }
            if (ctx.input.frame_pressed(Key::F2)) {
                debug_overlay.toggle_capture();
            }
#endif
            // Scene-side timing/counter recording is not free (games may walk system
            // snapshots and emit dozens of counters per phase), so only install the
            // sink when something will actually consume it.
            if (debug_overlay.visible() || debug_overlay.capture_active() || config.headless.profile ||
                config.headless.profile_render) {
                debug_overlay.options().record_timing = [this](std::string_view name, f64 ms) {
                    debug_overlay.record(name, ms);
                    record_profile_value(name, "scene", ms);
                };
                debug_overlay.options().record_status = [this](std::string_view name, std::string value) {
                    debug_overlay.set_status(name, std::move(value));
                };
            } else {
                debug_overlay.options().record_timing = {};
                debug_overlay.options().record_status = {};
            }
            if (config.headless.profile_render || config.headless.profile || debug_overlay.capture_active()) {
                debug_overlay.options().detailed_render_timings_enabled = true;
            }
            ctx.renderer.set_texture_batching_enabled(debug_overlay.options().texture_batching_enabled);
            ctx.renderer.set_overdraw_view(debug_overlay.options().overdraw_view);
        };
        make_scene_context = [this](FrameContext& ctx) {
#ifdef KIN_EXPERIMENTAL_3D
            if (config.rendering_3d && !renderer3d) {
                renderer3d = std::make_unique<Renderer3D>(ctx.renderer);
                scene_renderer3d = renderer3d.get();
            }
#endif
            return kin::SceneContext{
                .app = ctx.app,
                .window = ctx.window,
                .renderer = ctx.renderer,
                .input = ctx.input,
                .scenes = scenes,
                .dt = ctx.dt,
                .alpha = ctx.alpha,
                .is_top = true,
                .debug_options = &debug_overlay.options(),
                .rng = root_key,
                .report = &run_report,
                .renderer3d = scene_renderer3d,
                .services = services,
                .development = config.headless.development,
                .step = updates_run,
            };
        };
        // The system's app events (phones: background, foreground, low memory)
        // go to the game's own handler, if it gave one, then to every scene.
        window.app_event = [this, user = std::move(window.app_event)](FrameContext& ctx, AppEvent event) {
            if (user) {
                user(ctx, event);
            }
            kin::SceneContext scene_ctx = make_scene_context(ctx);
            scenes.app_event(scene_ctx, event);
        };

        driver = std::make_unique<WindowedAppSession>(
            window,
            [this](FrameContext& ctx) {
                if (!pipelines_prewarmed) {
                    pipelines_prewarmed = true;
                    if (!pipeline_file.empty()) {
                        std::ifstream in{pipeline_file};
                        const std::string record{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
                        const auto start = eval_telemetry ? std::chrono::steady_clock::now()
                                                          : std::chrono::steady_clock::time_point{};
                        ctx.renderer.prewarm_pipelines(record);
                        if (eval_telemetry && record.starts_with("kin.pipelines/1\n")) {
                            const auto elapsed = std::chrono::steady_clock::now() - start;
                            eval_telemetry.pipeline_prewarm_ms =
                                std::chrono::duration<double, std::milli>(elapsed).count();
                        }
                    }
                }
                prepare_frame(ctx);
                ++frames_run;
#ifdef KIN_ENABLE_RENDER_PROBE
                if (assessment) {
                    assessment->frame = frames_run;
                    assessment->views = 0;
                    const auto size = ctx.window.size();
                    assessment->width = size.x;
                    assessment->height = size.y;
                    if (!assessment->input.empty())
                        audit_input(ctx);
                }
#endif
#if KIN_ENABLE_RUNTIME_PROFILING
                if (profile_enabled) {
                    profile_session.set_frame(frames_run);
                }
#endif

                kin::SceneContext scene_ctx = make_scene_context(ctx);
                if (scene_ctx.development) {
                    runtime_detail::advance_development(scenes, static_cast<u64>(frames_run),
                                                        window.mode != AppMode::Headless);
                }
                sync_ui_direction();
#if KIN_ENABLE_RUNTIME_ASSETS
                runtime_detail::pump_scene_assets(config.asset_server, window.mode != AppMode::Headless);
                if (config.file_watcher && window.mode != AppMode::Headless) {
                    config.file_watcher->poll();
                }
#endif
#if KIN_ENABLE_SCENE_SERVER
                if (inspector && !inspector->admit_update()) {
                    return; // held by the tool (sim.pause); it still draws
                }
#endif
                // Once a frame, on its first step: the frame's events last
                // through all its steps, and a frame without steps keeps them
                // for the next.
                if (services && !services_pumped) {
                    services_pumped = true;
                    services->update();
                }
                scene_ctx.step = updates_run++; // this update's index
                const auto update_start = std::chrono::steady_clock::now();
                scenes.update(scene_ctx);
                follow_text_input(ctx.window);
                const f64 update_ms = ms_since(update_start);
                frame_update_total_ms += update_ms;
                ++frame_update_steps;
                debug_overlay.record("update", update_ms);
                record_profile("update", "runtime", update_start);
#ifdef KIN_ENABLE_DETERMINISM_CHECK
                if (config.headless.state_lockstep &&
                    !runtime_detail::state_lockstep_step(scenes, frames_run, lockstep_coverage)) {
                    ctx.app.quit();
                }
#endif

                if (run_report.failed) {
                    KIN_LOG_ERROR_F("runtime", "run report failed",
                                    (LogFields{{.name = "reason", .value = run_report.failure_reason}}));
                    ctx.app.quit();
                }

                if (config.headless.list_actions) {
                    std::ostream& out = config.action_output ? *config.action_output : std::cout;
                    write_available_actions(out, scenes.available_actions(ctx.input.map()));
                    ctx.app.quit();
                    const f64 frame_ms = ms_since(frame_start);
                    debug_overlay.record("frame.update_total", frame_update_total_ms);
                    debug_overlay.record("frame.update_steps", static_cast<f64>(frame_update_steps));
                    debug_overlay.record("frame.unaccounted", std::max(0.0, frame_ms - frame_update_total_ms));
                    debug_overlay.record("frame", frame_ms);
                    record_profile_value("frame.update_total", "runtime", frame_update_total_ms);
                    record_profile_value("frame.update_steps", "runtime", static_cast<f64>(frame_update_steps));
                    record_profile_value("frame.unaccounted", "runtime",
                                         std::max(0.0, frame_ms - frame_update_total_ms));
                    record_profile("frame", "runtime", frame_start);
                    frame_prepared = false;
                    return;
                }
            },
            [this](FrameContext& ctx) {
                prepare_frame(ctx);
#if KIN_ENABLE_SCENE_SERVER
                if (inspector) {
                    if (!inspector_context) {
                        inspector_context = std::make_unique<ServerContext>(
                            ctx.app, ctx.window, ctx.renderer, scenes, window, root_key,
                            window.fixed_dt > 0.0f ? window.fixed_dt : default_fixed_dt, false,
                            config.asset_server, scene_renderer3d);
                    }
                    inspector_context->set_renderer3d(scene_renderer3d); // made after the context, or made again
                    inspector->poll(*inspector_context, config.game);
                    if (ctx.app.waits_for_events() && !inspector->finished()) {
                        ctx.app.request_redraw(0.1f); // requests come without events
                    }
                }
#endif
                kin::SceneContext scene_ctx = make_scene_context(ctx);
                sync_ui_direction();
                f64 render_scene_ms = 0.0;
                f64 overlay_ms = 0.0;
                f64 present_ms = 0.0;
                if (!ctx.app.headless() || config.render_headless || config.headless.render ||
                    config.headless.profile_render || config.headless.profile || probe_requested) {
#ifdef KIN_ENABLE_RENDER_PROBE
                    draw_trace.begin_frame();
#endif
                    const auto render_start = std::chrono::steady_clock::now();
                    scenes.render(scene_ctx);
                    render_scene_ms = ms_since(render_start);
                    debug_overlay.record("render.scene", render_scene_ms);
                    record_profile("render.scene", "runtime", render_start);
#ifdef KIN_ENABLE_RENDER_PROBE
                    // The scene alone: before the debug overlay, which is not the game's.
                    if (probe) {
                        const Vec2i output = ctx.window.size();
                        if (assessment) {
                            assessment->emit("frame", [&](JsonWriter& json) {
                                json.field("width", output.x).field("height", output.y);
                                if (assessment->simulation && scenes.top()) {
                                    json.field("scene", scenes.top()->name()).key("state").begin_object();
                                    scenes.top()->write_report(json);
                                    json.end_object();
                                }
                            });
                            if (assessment->render) {
                                for (const DrawRecord& draw : draw_trace.draws()) {
                                    if (!draw.source)
                                        continue;
                                    const auto source = draw_trace.source_info(draw.source);
                                    assessment->emit("draw", [&](JsonWriter& json) {
                                        json.field("source", draw.source).field("name", source.name);
                                        audit::rect(json, "rect", draw.bounds);
                                    });
                                }
                            }
                        }
                        const Vec2f a = ctx.renderer.window_to_logical({0.0f, 0.0f});
                        const Vec2f b =
                            ctx.renderer.window_to_logical({static_cast<f32>(output.x), static_cast<f32>(output.y)});
                        Vec2i size;
                        if (ctx.renderer.read_rgba({a.x, a.y, b.x - a.x, b.y - a.y}, probe_pixels, size)) {
                            probe->add_frame(probe_pixels, size, draw_trace.draws());
                        }
                    }
#endif

                    const auto overlay_start = std::chrono::steady_clock::now();
                    debug_overlay.render(ctx.input, ctx.renderer);
                    overlay_ms = ms_since(overlay_start);
                    debug_overlay.record("render.debug_overlay", overlay_ms);
                    record_profile("render.debug_overlay", "runtime", overlay_start);

                    // GPU frame timing costs a fence and a waiting thread, so only when
                    // someone reads it.
                    ctx.renderer.set_gpu_timing_enabled(profile_enabled || log_frame_stats || bool(eval_telemetry) ||
                                                        config.headless.profile_render || debug_overlay.visible());
                    const auto present_start = std::chrono::steady_clock::now();
                    ctx.renderer.present();
                    present_ms = ms_since(present_start);
                    if (!capture_frames.empty() && frames_run == capture_frames.back()) {
                        if (!ctx.renderer.save_png("frame-" + std::to_string(frames_run) + ".png"))
                            throw std::runtime_error("Could not save evaluation frame");
                        capture_frames.pop_back();
                    }
                    debug_overlay.record("present", present_ms);
                    record_profile("present", "runtime", present_start);
                    const RendererBackendStats present_stats = ctx.renderer.backend_stats();
                    debug_overlay.record("present.flush", present_stats.last_present_flush_ms);
                    debug_overlay.record("present.backend", present_stats.last_present_backend_ms);
#if KIN_ENABLE_RUNTIME_PROFILING
                    if (profile_enabled) {
                        profile_session.record("present.flush", "runtime",
                                               static_cast<u64>(present_stats.last_present_flush_ms * 1'000'000.0));
                        profile_session.record("present.backend", "runtime",
                                               static_cast<u64>(present_stats.last_present_backend_ms * 1'000'000.0));
                    }
#endif

                    if (ctx.renderer.backend_name() == "SDL_GPU") {
                        debug_overlay.record("gpu.wait", present_stats.last_gpu_wait_ms);
                        record_profile_value("gpu.wait", "runtime", present_stats.last_gpu_wait_ms);
                        // Not a time: how many times each screen pixel was shaded.
                        debug_overlay.record("render.overdraw", present_stats.last_overdraw);
                        record_profile_value("render.overdraw", "runtime", present_stats.last_overdraw);
                        // Only new samples: a frame without one would repeat the last.
                        if (present_stats.gpu_frames_sampled != gpu_frames_sampled) {
                            gpu_frames_sampled = present_stats.gpu_frames_sampled;
                            debug_overlay.record("gpu.frame", present_stats.last_gpu_frame_ms);
                            record_profile_value("gpu.frame", "runtime", present_stats.last_gpu_frame_ms);
                        }
                        for (const GpuScopeTiming& scope : ctx.renderer.take_gpu_scope_timings()) {
                            const std::string name = "gpu." + scope.name;
                            debug_overlay.record(name, scope.ms);
                            record_profile_value(name, "runtime", scope.ms);
                            // Not a time: the scope's share of render.overdraw.
                            debug_overlay.record("overdraw." + scope.name, scope.overdraw);
                            record_profile_value("overdraw." + scope.name, "runtime", scope.overdraw);
                        }
                    }
                }

                const f64 frame_ms = ms_since(frame_start);
                const f64 render_total_ms = render_scene_ms + overlay_ms + present_ms;
                const f64 accounted_ms = frame_update_total_ms + render_total_ms;
                const f64 unaccounted_ms = std::max(0.0, frame_ms - accounted_ms);
                const AppFrameStats& app_frame = ctx.app.frame_stats();
                if (eval_telemetry) {
                    const auto now = std::chrono::steady_clock::now();
                    const auto interval = eval_previous.time_since_epoch().count()
                        ? std::chrono::duration<double, std::milli>(now - eval_previous).count() : 0.0;
                    eval_previous = now;
                    eval_telemetry.record("main", eval_frame++, interval, frame_ms, frame_update_total_ms,
                                          render_scene_ms, present_ms, ctx.renderer.backend_stats());
                }
#if KIN_ENABLE_SCENE_SERVER
                if (inspector_context) { // the tool watching it reads these (frame.timing)
                    inspector_context->record_frame_timing({.update_ms = frame_update_total_ms,
                                                            .render_ms = render_scene_ms + overlay_ms,
                                                            .present_ms = present_ms,
                                                            .interval_ms = static_cast<f64>(app_frame.raw_frame_time) * 1000.0});
                }
#endif
                debug_overlay.record("frame.update_total", frame_update_total_ms);
                debug_overlay.record("frame.update_steps", static_cast<f64>(frame_update_steps));
                debug_overlay.record("app.raw_frame", static_cast<f64>(app_frame.raw_frame_time) * 1000.0);
                debug_overlay.record("app.pacing_wait", static_cast<f64>(app_frame.pacing_wait) * 1000.0);
                debug_overlay.record("app.clamped_frame", static_cast<f64>(app_frame.clamped_frame_time) * 1000.0);
                debug_overlay.record("app.accumulator_before",
                                     static_cast<f64>(app_frame.accumulator_before_update) * 1000.0);
                debug_overlay.record("app.accumulator_after",
                                     static_cast<f64>(app_frame.accumulator_after_update) * 1000.0);
                debug_overlay.record("app.hit_max_steps", app_frame.hit_max_steps ? 1.0 : 0.0);
                debug_overlay.record("frame.render_total", render_total_ms);
                debug_overlay.record("frame.unaccounted", unaccounted_ms);
                debug_overlay.record("frame", frame_ms);
                record_profile_value("frame.update_total", "runtime", frame_update_total_ms);
                record_profile_value("frame.update_steps", "runtime", static_cast<f64>(frame_update_steps));
                record_profile_value("app.raw_frame", "runtime", static_cast<f64>(app_frame.raw_frame_time) * 1000.0);
                record_profile_value("app.clamped_frame", "runtime",
                                     static_cast<f64>(app_frame.clamped_frame_time) * 1000.0);
                record_profile_value("app.accumulator_before", "runtime",
                                     static_cast<f64>(app_frame.accumulator_before_update) * 1000.0);
                record_profile_value("app.accumulator_after", "runtime",
                                     static_cast<f64>(app_frame.accumulator_after_update) * 1000.0);
                record_profile_value("app.hit_max_steps", "runtime", app_frame.hit_max_steps ? 1.0 : 0.0);
                record_profile_value("app.pacing_wait", "runtime", static_cast<f64>(app_frame.pacing_wait) * 1000.0);
                record_profile_value("frame.render_total", "runtime", render_total_ms);
                record_profile_value("frame.unaccounted", "runtime", unaccounted_ms);
                record_profile("frame", "runtime", frame_start);
                if (log_frame_stats && ++logged_frames % 120 == 0) {
                    // fps from the time between frames, which includes waiting on the GPU
                    // and the frame rate cap; frame_ms is the work alone.
                    const DebugTimingStats interval = debug_overlay.stats("app.raw_frame");
                    const DebugTimingStats frame = debug_overlay.stats("frame");
                    const DebugTimingStats present = debug_overlay.stats("present.backend");
                    const DebugTimingStats pacing = debug_overlay.stats("app.pacing_wait");
                    const DebugTimingStats gpu_wait = debug_overlay.stats("gpu.wait");
                    const DebugTimingStats gpu_frame = debug_overlay.stats("gpu.frame");
                    const f64 fps = interval.median_ms > 0.0001 ? 1000.0 / interval.median_ms : 0.0;
                    KIN_LOG_INFO_F("runtime", "frame stats",
                                   (LogFields{
                                       {.name = "fps", .value = std::to_string(fps)},
                                       {.name = "frame_interval_ms", .value = std::to_string(interval.median_ms)},
                                       {.name = "frame_ms", .value = std::to_string(frame.median_ms)},
                                       {.name = "pacing_wait_ms", .value = std::to_string(pacing.median_ms)},
                                       {.name = "present_backend_ms", .value = std::to_string(present.median_ms)},
                                       {.name = "gpu_wait_ms", .value = std::to_string(gpu_wait.median_ms)},
                                       {.name = "gpu_frame_ms", .value = std::to_string(gpu_frame.median_ms)},
                                   }));
                }
                // A windowed run with --frames runs the real loop (real time, frame rate
                // cap) and stops after that many rendered frames.
                if (windowed_frame_limit > 0 && ++frames_rendered >= windowed_frame_limit) {
                    ctx.app.quit();
                }
                frame_prepared = false;
            });
    }

    int finish_reports() {

#if KIN_ENABLE_RUNTIME_PROFILING
        if (config.headless.profile_render) {
            write_render_profile_report(std::cout, debug_overlay, window.max_frames);
        }
#endif

#if KIN_ENABLE_RUNTIME_PROFILING
        if (profile_enabled) {
            profile_session.stop();
            if (config.headless.profile_lines) {
                set_current_profile_session(nullptr);
            }

            const auto ensure_parent = [](const std::string& path) {
                const std::filesystem::path file_path{path};
                const std::filesystem::path parent = file_path.parent_path();
                if (!parent.empty()) {
                    std::filesystem::create_directories(parent);
                }
            };
            const auto write_text = [&](std::ostream& out) {
                write_profile_text(out, profile_session, 48, "runtime profile");
            };
            const auto write_json = [&](std::ostream& out) {
                write_profile_json(out, profile_session, "kin.profile/1");
            };

            if (config.profile_text_output) {
                write_text(*config.profile_text_output);
            } else if (config.headless.profile_text_path == "-") {
                write_text(std::cout);
            } else if (!config.headless.profile_text_path.empty()) {
                ensure_parent(config.headless.profile_text_path);
                std::ofstream file(config.headless.profile_text_path);
                if (!file) {
                    KIN_LOG_ERROR_F("runtime", "failed to open profile text path",
                                    (LogFields{{.name = "path", .value = config.headless.profile_text_path}}));
                    return 1;
                }
                write_text(file);
            } else if (config.headless.profile && config.headless.profile_json_path.empty() &&
                       !config.profile_json_output) {
                write_text(std::cout);
            }

            if (config.profile_json_output) {
                write_json(*config.profile_json_output);
            } else if (config.headless.profile_json_path == "-") {
                write_json(std::cout);
            } else if (!config.headless.profile_json_path.empty()) {
                ensure_parent(config.headless.profile_json_path);
                std::ofstream file(config.headless.profile_json_path);
                if (!file) {
                    KIN_LOG_ERROR_F("runtime", "failed to open profile json path",
                                    (LogFields{{.name = "path", .value = config.headless.profile_json_path}}));
                    return 1;
                }
                write_json(file);
            }
        }
#endif

#ifdef KIN_ENABLE_RENDER_PROBE
        if (probe) {
            const auto write_probe = [&](std::ostream& out) {
                JsonWriter json(out);
                probe->write_json(json);
                out << '\n';
            };
            KIN_LOG_INFO_F(
                "runtime", "render probe done",
                (LogFields{
                    {.name = "frames", .value = std::to_string(probe->frame_count())},
                    {.name = "spikes", .value = std::to_string(probe->event_count(RenderProbeEventKind::Spike))},
                    {.name = "flickers", .value = std::to_string(probe->event_count(RenderProbeEventKind::Flicker))},
                }));
            const std::string& path = config.headless.probe_render_path;
            if (config.probe_output) {
                write_probe(*config.probe_output);
            } else if (path == "-") {
                write_probe(std::cout);
            } else if (!path.empty()) {
                const std::filesystem::path parent = std::filesystem::path{path}.parent_path();
                if (!parent.empty()) {
                    std::filesystem::create_directories(parent);
                }
                std::ofstream file(path);
                if (!file) {
                    KIN_LOG_ERROR_F("runtime", "failed to open render probe path",
                                    (LogFields{{.name = "path", .value = path}}));
                    return 1;
                }
                write_probe(file);
            }
        }
#endif

        if (want_report) {
            if (!report_snapshot)
                snapshot_run(report_snapshot.emplace().json, config.headless.seed, frames_run, scenes, config.localization);
            JsonWriter& json = report_snapshot->json;
            json.field("status", run_report.failed ? "failed" : "ok");
            if (run_report.failed)
                json.field("failure_reason", run_report.failure_reason);
            json.end_object();
            const auto emit_report = [&](std::ostream& out) { out << report_snapshot->data.str() << '\n'; };
            if (config.report_output) {
                emit_report(*config.report_output);
            } else if (config.headless.report_path == "-") {
                emit_report(std::cout);
            } else {
                std::ofstream file(config.headless.report_path);
                if (file) {
                    emit_report(file);
                } else {
                    KIN_LOG_ERROR_F("runtime", "failed to open report path",
                                    (LogFields{{.name = "path", .value = config.headless.report_path}}));
                    return 1;
                }
            }
        }

        KIN_LOG_INFO_F("runtime", "scene app stopped",
                       (LogFields{
                           {.name = "frames", .value = std::to_string(frames_run)},
                           {.name = "failed", .value = run_report.failed ? "true" : "false"},
                           {.name = "reason", .value = run_report.failure_reason},
                       }));
        return run_report.failed ? 1 : 0;
    }

    int finish() {
        if (finished)
            return result;
        finished = true;
        result = 1; // shutdown exceptions must never leave a successful status
        std::exception_ptr shutdown_error;
        try {
            if (driver)
                driver->finish();
        } catch (const std::exception& error) {
            run_report.fail(error.what());
            shutdown_error = std::current_exception();
        } catch (...) {
            run_report.fail("Scene shutdown failed");
            shutdown_error = std::current_exception();
        }
        game_id_reset.restore();
        result = finish_reports();
        if (shutdown_error)
            std::rethrow_exception(shutdown_error);
        return result;
    }
    int run() {
        if (!finished) {
            try {
                driver->run();
            } catch (const std::exception& error) {
                return stop_after_error(error.what());
            } catch (...) {
                return stop_after_error("an exception that is not a std::exception");
            }
        }
        return finish();
    }
    bool step(f32 elapsed_seconds) {
        if (finished)
            return false;
        try {
            if (!driver->step(elapsed_seconds)) {
                finish();
                return false;
            }
        } catch (const std::exception& error) {
            stop_after_error(error.what());
            return false;
        } catch (...) {
            stop_after_error("an exception that is not a std::exception");
            return false;
        }
        return true;
    }
};

SceneAppSession::SceneAppSession(SceneAppConfig config, std::unique_ptr<SceneManager> scenes,
                                 std::shared_ptr<void> keep_alive)
    : _impl(std::make_unique<Impl>(std::move(config), std::move(scenes), nullptr, std::move(keep_alive))) {}
SceneAppSession::SceneAppSession(SceneAppConfig config, SceneManager& scenes)
    : _impl(std::make_unique<Impl>(std::move(config), nullptr, &scenes, nullptr)) {}
SceneAppSession::~SceneAppSession() = default;
bool SceneAppSession::step(f32 elapsed_seconds) {
    return _impl->step(elapsed_seconds);
}
int SceneAppSession::run() {
    return _impl->run();
}
int SceneAppSession::finish() {
    return _impl->finish();
}
int SceneAppSession::exit_code() const {
    return _impl->finished ? _impl->result : (_impl->run_report.failed ? 1 : 0);
}
bool SceneAppSession::finished() const {
    return _impl->finished;
}
SceneManager& SceneAppSession::scenes() {
    return _impl->scenes;
}
WindowedAppSession* SceneAppSession::windowed() {
    return _impl->driver.get();
}

int run_scene_app(const SceneAppConfig& config, SceneManager& scenes) {
    SceneAppSession session(config, scenes);
    return session.run();
}

#ifndef __EMSCRIPTEN__
int run_scene_app(SceneAppConfig config, std::unique_ptr<SceneManager> scenes, std::shared_ptr<void> keep_alive) {
    SceneAppSession session(std::move(config), std::move(scenes), std::move(keep_alive));
    return session.run();
}
#endif

} // namespace kin
