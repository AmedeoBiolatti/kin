#include <kin/platform/window.hpp>
#include <kin/platform/app.hpp>
#include <kin/platform/log.hpp>
#include <kin/platform/user_data.hpp>

#include <SDL3/SDL.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <optional>
#include <sstream>
#include <vector>

namespace {

void test_logging() {
    std::ostringstream text_out;
    std::vector<kin::LogEvent> events;
    kin::set_logger_config({
        .min_level = kin::LogLevel::Info,
        .format = kin::LogFormat::Text,
        .sdl_sink = false,
        .stream = &text_out,
        .memory_events = &events,
    });

    KIN_LOG_DEBUG("platform", "filtered");
    KIN_LOG_INFO_F("platform",
                   "hello",
                   (kin::LogFields{
                       {.name = "answer", .value = "42"},
                   }));

    assert(events.size() == 1);
    assert(events[0].level == kin::LogLevel::Info);
    assert(events[0].category == "platform");
    assert(events[0].message == "hello");
    assert(events[0].fields.size() == 1);
    assert(events[0].fields[0].name == "answer");
    assert(events[0].fields[0].value == "42");

    const std::string text = text_out.str();
    assert(text.find("INFO platform: hello answer=42") != std::string::npos);

    const int expected_line = __LINE__ + 1;
    KIN_LOG_WARN("platform", "macro source");
    assert(events.back().file != nullptr);
    assert(std::string{events.back().file}.find("platform_tests.cpp") != std::string::npos);
    assert(events.back().line == expected_line);

    kin::LogEvent escaped{
        .time_ns = 7,
        .level = kin::LogLevel::Error,
        .category = "platform",
        .message = "a\"b\\c\n",
        .file = "file.cpp",
        .line = 3,
        .thread = "main",
        .fields = {{.name = "path", .value = "c:\\tmp\\x"}},
    };
    const std::string json = kin::format_log_json_line(escaped);
    assert(json.find("\"schema\":\"kin.log/1\"") != std::string::npos);
    assert(json.find("\"message\":\"a\\\"b\\\\c\\n\"") != std::string::npos);
    assert(json.find("\"fields\":{\"path\":\"c:\\\\tmp\\\\x\"}") != std::string::npos);

    std::ostringstream compat_out;
    std::vector<kin::LogEvent> compat_events;
    kin::set_logger_config({
        .min_level = kin::LogLevel::Debug,
        .format = kin::LogFormat::JsonLines,
        .sdl_sink = false,
        .stream = &compat_out,
        .memory_events = &compat_events,
    });
    kin::log_error("compat");
    assert(compat_events.size() == 1);
    assert(compat_events[0].level == kin::LogLevel::Error);
    assert(compat_events[0].category == "app");
    assert(compat_out.str().find("\"level\":\"ERROR\"") != std::string::npos);

    const std::filesystem::path log_path = std::filesystem::temp_directory_path() / "kin-platform-log.jsonl";
    std::filesystem::remove(log_path);
    kin::set_logger_config({
        .min_level = kin::LogLevel::Trace,
        .format = kin::LogFormat::Text,
        .sdl_sink = false,
        .file_path = log_path,
    });
    KIN_LOG_INFO_F("platform", "file sink", (kin::LogFields{{.name = "ok", .value = "true"}}));
    kin::set_logger_config({
        .min_level = kin::LogLevel::Debug,
        .format = kin::LogFormat::Text,
        .sdl_sink = false,
    });
    std::ifstream file{log_path};
    std::string line;
    std::getline(file, line);
    assert(line.find("\"schema\":\"kin.log/1\"") != std::string::npos);
    assert(line.find("\"message\":\"file sink\"") != std::string::npos);
    assert(line.find("\"ok\":\"true\"") != std::string::npos);
    file.close();
    std::filesystem::remove(log_path);
}

// The player's data folder comes from the environment, whatever characters their name has.
void test_user_data_dir_environment() {
#if defined(_WIN32)
    const std::wstring before = _wgetenv(L"APPDATA") ? _wgetenv(L"APPDATA") : L"";
    const std::wstring folder = L"C:\\Users\\Zo\u00eb \u6771\u4eac\\AppData\\Roaming";
    _wputenv_s(L"APPDATA", folder.c_str());
    assert(kin::user_data_dir("game") == std::filesystem::path{folder} / "game");
    _wputenv_s(L"APPDATA", before.c_str());
#elif !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)
    const char* set = std::getenv("XDG_DATA_HOME");
    const std::optional<std::string> before = set ? std::optional<std::string>{set} : std::nullopt;
    setenv("XDG_DATA_HOME", "/home/Zo\u00eb \u6771\u4eac/data", 1);
    assert(kin::user_data_dir("game") == std::filesystem::path{"/home/Zo\u00eb \u6771\u4eac/data/game"});
    setenv("XDG_DATA_HOME", "", 1); // empty is as unset, not the folder the game was started from
    assert(kin::user_data_dir("game").is_absolute());
    before ? setenv("XDG_DATA_HOME", before->c_str(), 1) : unsetenv("XDG_DATA_HOME");
#endif
}

// A log file with a bound keeps the latest lines, in it and in the one before it.
void test_log_file_bound() {
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "kin-platform-log-bound";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    constexpr kin::u64 bound = 4096;
    kin::set_logger_config({.sdl_sink = false, .file_path = dir / "log.txt", .max_file_bytes = bound});
    constexpr int lines = 200;
    for (int i = 0; i < lines; ++i) {
        KIN_LOG_WARN("platform", "line " + std::to_string(i) + ".");
    }
    kin::set_logger_config({.sdl_sink = false});
    const auto text_of = [](const std::filesystem::path& path) {
        std::ifstream in{path, std::ios::binary};
        return std::string{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    };
    const std::string older = text_of(dir / "log.older.txt"), latest = text_of(dir / "log.txt");
    assert(!older.empty() && older.size() <= bound && !latest.empty() && latest.size() <= bound);
    const std::string kept = older + latest;
    const auto count = std::ranges::count(kept, '\n');
    for (int i = lines - static_cast<int>(count); i < lines; ++i) { // the last ones, none missing between the two
        assert(kept.find("line " + std::to_string(i) + ".") != std::string::npos);
    }
    assert(count > 10 && count < lines);
    assert(std::ranges::distance(std::filesystem::directory_iterator{dir}) == 2);
    kin::set_logger_config({.sdl_sink = false, .file_path = dir / "log.txt", .max_file_bytes = bound});
    KIN_LOG_WARN("platform", std::string(3 * bound, 'x'));
    KIN_LOG_WARN("platform", "still logging");
    kin::set_logger_config({.sdl_sink = false});
    const std::string after = text_of(dir / "log.txt");
    assert(after.size() <= bound && text_of(dir / "log.older.txt").size() <= bound);
    assert(after.find("still logging") != std::string::npos);
    std::filesystem::remove_all(dir);
}

} // namespace

// Steps per frame for `frames` frame times, as App::run's accumulator takes them.
std::vector<int> steps_per_frame(const std::vector<float>& frame_times, float tolerance, double* debt = nullptr) {
    constexpr float dt = 1.0f / 60.0f;
    kin::FrameTimeSnapper snapper;
    float accumulator = 0.0001f; // a remainder right at the edge: the worst case
    std::vector<int> steps;
    for (const float t : frame_times) {
        accumulator += snapper.advance(t, dt, tolerance);
        int n = 0;
        while (accumulator >= dt) {
            accumulator -= dt;
            ++n;
        }
        steps.push_back(n);
    }
    if (debt) {
        *debt = snapper.debt();
    }
    return steps;
}

void test_frame_time_snapper() {
    // 60 Hz with +-0.4 ms of jitter: unsnapped, frames run 0 or 2 steps.
    std::vector<float> jittery;
    for (int i = 0; i < 600; ++i) {
        jittery.push_back(1.0f / 60.0f + (i % 2 ? 0.0004f : -0.0004f) * static_cast<float>((i * 7) % 5) / 4.0f);
    }
    const auto uneven = [](const std::vector<int>& steps) {
        return std::count_if(steps.begin(), steps.end(), [](int n) { return n != 1; });
    };
    assert(uneven(steps_per_frame(jittery, 0.0f)) > 100);
    assert(uneven(steps_per_frame(jittery, 0.001f)) == 0);

    // A 59.94 Hz display: snapped every frame, and game time keeps up by
    // skipping one step once the lag adds up to a whole one.
    std::vector<float> ntsc(3000, 1.0f / 59.94f);
    double debt = 0.0;
    const std::vector<int> steps = steps_per_frame(ntsc, 0.001f, &debt);
    const long total = std::accumulate(steps.begin(), steps.end(), 0L);
    assert(uneven(steps) >= 2 && uneven(steps) <= 4); // about one every 1000 frames
    assert(std::abs(static_cast<double>(total) / 60.0 + debt - 3000.0 / 59.94) < 1.0 / 60.0);
    assert(std::abs(debt) < 1.0 / 60.0);

    // A hitch near three steps counts as three; one off the grid is untouched.
    kin::FrameTimeSnapper snapper;
    assert(std::abs(snapper.advance(0.0502f, 1.0f / 60.0f, 0.001f) - 0.05f) < 1e-6f);
    assert(snapper.advance(0.0420f, 1.0f / 60.0f, 0.001f) == 0.0420f);
    assert(snapper.advance(0.0069f, 1.0f / 60.0f, 0.001f) == 0.0069f); // 144 Hz, unpaced
}

void push_wheel_notch() {
    SDL_Event event{};
    event.type = SDL_EVENT_MOUSE_WHEEL;
    event.wheel.y = 1.0f;
    const bool pushed = SDL_PushEvent(&event);
    assert(pushed);
    (void)pushed;
}

// Each wheel notch reaches exactly one fixed step through App::run: mouse_wheel_y()
// adds up across 0-step frames and is used up by a frame's first step, while
// frame_mouse_wheel_y() (what ui2 scrolls with) lives one rendered frame, stepped or
// not. time_scale picks the steps: 0 runs none, a huge one runs max_steps.
void test_mouse_wheel_reaches_one_step() {
    kin::App app{{.mode = kin::AppMode::Headless, .max_steps = 3}};
    std::vector<float> step_wheel;
    std::vector<int> step_numbers;
    std::vector<float> render_wheel;
    std::vector<int> render_steps;
    app.set_time_scale(0.0f);
    push_wheel_notch();
    app.run([&](float) {
        step_wheel.push_back(app.input().mouse_wheel_y());
        step_numbers.push_back(app.frame_stats().update_steps);
    },
            [&](float) {
        render_wheel.push_back(app.input().frame_mouse_wheel_y());
        render_steps.push_back(app.frame_stats().update_steps);
        switch (render_wheel.size()) {
        case 1: // 0-step frame with a notch; another follows
            push_wheel_notch();
            break;
        case 2: // the next frame steps and sees both
            app.set_time_scale(1e9f);
            break;
        case 3: // a frame with one notch and three steps
            push_wheel_notch();
            break;
        default:
            app.quit();
            break;
        }
    });
    assert((render_steps == std::vector<int>{0, 0, 3, 3}));
    assert((render_wheel == std::vector<float>{1.0f, 1.0f, 0.0f, 1.0f}));
    assert((step_wheel == std::vector<float>{2.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f}));
    // update_steps counts the step being run, as under run_for.
    assert((step_numbers == std::vector<int>{1, 2, 3, 1, 2, 3}));
}

void push_quit() {
    SDL_Event event{};
    event.type = SDL_EVENT_QUIT;
    const bool pushed = SDL_PushEvent(&event);
    assert(pushed);
    (void)pushed;
}

// Asked to quit while the app holds closing: it goes on, told, until it quits
// itself (or forgets the request); not held, it stops at once.
void push_event(SDL_EventType type) {
    SDL_Event event{};
    event.type = type;
    SDL_PushEvent(&event); // app events go to event watchers as they are pushed
}

// The system's app events (phones): given to the handler as they come; in the
// background nothing steps or draws, and the time away is not played after.
void test_app_events() {
    kin::App app{{.mode = kin::AppMode::Headless}};
    std::vector<kin::AppEvent> seen;
    app.on_app_event([&](kin::AppEvent event) { seen.push_back(event); });
    int steps = 0;
    int drawn = 0;
    app.start_loop([&](float) { ++steps; }, [&](float) { ++drawn; });
    assert(app.step_loop(1.0f / 60.0f) && steps == 1 && drawn == 1);

    push_event(SDL_EVENT_WILL_ENTER_BACKGROUND);
    push_event(SDL_EVENT_DID_ENTER_BACKGROUND);
    assert(seen == std::vector{kin::AppEvent::Background} && app.in_background());
    assert(app.step_loop(1.0f / 60.0f) && steps == 1 && drawn == 1); // away: nothing

    push_event(SDL_EVENT_WILL_ENTER_FOREGROUND);
    push_event(SDL_EVENT_DID_ENTER_FOREGROUND);
    assert(seen.size() == 2 && seen[1] == kin::AppEvent::Foreground && !app.in_background());
    // The next frame's time is the time away (5 s here): drawn, not played.
    assert(app.step_loop(5.0f) && steps == 1 && drawn == 2);
    assert(app.step_loop(1.0f / 60.0f) && steps == 2 && drawn == 3);

    push_event(SDL_EVENT_LOW_MEMORY);
    assert(seen.size() == 3 && seen[2] == kin::AppEvent::LowMemory && app.running());

    // Ending the app is not asked about, even held.
    app.hold_close(true);
    push_event(SDL_EVENT_TERMINATING);
    assert(seen.size() == 4 && seen[3] == kin::AppEvent::Terminating);
    assert(!app.step_loop(1.0f / 60.0f) && !app.running());
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
}

// The frame rate cap: as set, or the system's default for 0 (none on a
// desktop; phone_max_fps on a phone, the build this runs in is not one).
void test_max_fps_default() {
    kin::App app{{.mode = kin::AppMode::Headless, .max_fps = 144.0f}};
    assert(app.max_fps() == 144.0f);
    app.set_max_fps(30.0f);
    assert(app.max_fps() == 30.0f);
    app.set_max_fps(0.0f);
    assert(app.max_fps() == 0.0f);
    app.set_max_fps(std::nanf(""));
    assert(app.max_fps() == 0.0f);
    static_assert(kin::phone_max_fps == 60.0f);
}

void test_close_held() {
    {
        kin::App app{{.mode = kin::AppMode::Headless}};
        app.hold_close(true);
        int frames = 0;
        int asked_at = 0;
        push_quit();
        app.run([](float) {}, [&](float) {
            ++frames;
            if (app.close_asked() && asked_at == 0) {
                asked_at = frames;
                app.forget_close(); // stays: asked again below
                push_quit();
            } else if (app.close_asked()) {
                app.quit();
            }
        });
        assert(asked_at == 1 && frames == 2);
    }
    {
        kin::App app{{.mode = kin::AppMode::Headless}};
        int frames = 0;
        push_quit();
        app.run([](float) {}, [&](float) {
            if (++frames > 5) {
                app.quit();
            }
        });
        assert(frames == 0); // stopped by the request, before a frame is drawn
    }
}

void push_motion(float dx, float dy) {
    SDL_Event event{};
    event.type = SDL_EVENT_MOUSE_MOTION;
    event.motion.xrel = dx;
    event.motion.yrel = dy;
    const bool pushed = SDL_PushEvent(&event);
    assert(pushed);
    (void)pushed;
}

// Mouse motion (what relative mouse mode reports, for mouse look) reaches update()
// as the wheel does: mouse_motion() adds up across 0-step frames and is used up by
// a frame's first step; frame_mouse_motion() is the rendered frame's own.
void test_mouse_motion_reaches_one_step() {
    kin::App app{{.mode = kin::AppMode::Headless, .max_steps = 3}};
    std::vector<kin::Vec2f> step_motion;
    std::vector<kin::Vec2f> render_motion;
    app.set_time_scale(0.0f);
    push_motion(3.0f, -1.0f);
    app.run([&](float) { step_motion.push_back(app.input().mouse_motion()); },
            [&](float) {
        render_motion.push_back(app.input().frame_mouse_motion());
        switch (render_motion.size()) {
        case 1: // 0-step frame; more motion follows
            push_motion(2.0f, 0.5f);
            break;
        case 2: // the next frame steps and sees both
            app.set_time_scale(1e9f);
            break;
        case 3: // motion, then a frame of three steps
            push_motion(-4.0f, 4.0f);
            break;
        default:
            app.quit();
            break;
        }
    });
    using V = kin::Vec2f;
    assert((render_motion == std::vector<V>{{3.0f, -1.0f}, {2.0f, 0.5f}, {0.0f, 0.0f}, {-4.0f, 4.0f}}));
    assert((step_motion == std::vector<V>{{5.0f, -0.5f}, {}, {}, {-4.0f, 4.0f}, {}, {}}));
    app.input().begin_frame();
    assert(app.input().frame_mouse_motion() == V{} && app.input().mouse_motion() == V{});
    app.input().set_mouse_motion({1.0f, 2.0f});
    assert(app.input().frame_mouse_motion() == (V{1.0f, 2.0f}));
    app.input().consume_frame_edges();
    assert(app.input().frame_mouse_motion() == V{} && app.input().mouse_motion() == (V{1.0f, 2.0f}));
}

void test_window_area_at() {
    using kin::WindowArea;
    // A 300x200 window: a 30 high title bar with a button in it, 4 point edges.
    const kin::WindowChrome chrome{.drag = {{0, 0, 300, 30}}, .exclude = {{250, 0, 50, 30}}, .resize_border = 4};
    const kin::Vec2f size{300, 200};
    const auto at = [&](float x, float y, bool resizable = true) { return kin::window_area_at(chrome, {x, y}, size, resizable); };
    assert(at(100, 15) == WindowArea::Drag);
    assert(at(260, 15) == WindowArea::Client); // the button
    assert(at(100, 100) == WindowArea::Client);
    assert(at(100, 2) == WindowArea::ResizeTop);
    assert(at(1, 1) == WindowArea::ResizeTopLeft);
    assert(at(299, 1) == WindowArea::ResizeTopRight);
    assert(at(1, 100) == WindowArea::ResizeLeft);
    assert(at(299, 100) == WindowArea::ResizeRight);
    assert(at(1, 199) == WindowArea::ResizeBottomLeft);
    assert(at(150, 199) == WindowArea::ResizeBottom);
    assert(at(299, 199) == WindowArea::ResizeBottomRight);
    assert(at(100, 2, false) == WindowArea::Drag); // not resizable (or maximized): no edges
    assert(at(260, 2, false) == WindowArea::Client);
}

// Actions bound to a controller's buttons and sticks' ways; axes from keys
// and sticks, less a dead zone; all of it written and read back.
void test_gamepad_bindings_and_axes() {
    kin::InputMap map;
    map.bind("jump", kin::Key::Space);
    map.bind("jump", kin::PadControl::A);
    map.bind("left", kin::PadControl::LeftStickLeft);
    map.set_axis({.name = "move_x",
                  .negative = {*kin::parse_binding_text("key:A")},
                  .positive = {*kin::parse_binding_text("key:D"), *kin::parse_binding_text("pad:dpad_right")},
                  .sticks = {{.axis = kin::PadAxis::LeftX}},
                  .dead_zone = 0.2f});
    map.set_axis({.name = "move_y", .sticks = {{.axis = kin::PadAxis::LeftY, .inverted = true}}});

    kin::Input input;
    input.set_map(map);
    assert(input.axis("move_x") == 0.0f && input.axis("nothing") == 0.0f);
    kin::GamepadState pad{.connected = true};
    pad.set_button(kin::GamepadButton::A, true);
    pad.left_x = -0.6f;
    pad.left_y = 0.6f; // up
    input.set_gamepad(pad);
    assert(input.pressed("jump") && input.held("jump") && input.frame_pressed("jump") && input.held("left"));
    // Past the dead zone (0.2): (0.6 - 0.2) / 0.8 = 0.5 of the way; down positive once inverted.
    assert(std::abs(input.axis("move_x") + 0.5f) < 1e-4f && std::abs(input.axis("move_y") + 0.5f) < 1e-4f);
    input.advance_step_edges();
    assert(!input.pressed("jump") && input.held("jump"));
    pad.set_button(kin::GamepadButton::A, false);
    pad.left_x = 0.1f; // in the dead zone
    input.set_gamepad(pad);
    assert(input.released("jump") && !input.held("left") && input.axis("move_x") == 0.0f);
    // A key held: all the way, pushed further than the stick.
    input.set_action_held("jump", true); // Space; and D through an action bound to it
    kin::InputMap with_right = map;
    with_right.bind("right", kin::Key::D);
    input.set_map(with_right);
    input.set_action_held("right", true);
    assert(input.axis("move_x") == 1.0f);
    // No controller: its sticks read nothing.
    input.set_action_held("right", false);
    input.set_gamepad({});
    assert(input.axis("move_x") == 0.0f && !input.held("left"));

    const std::string text = kin::serialize_input_map(map);
    assert(text.find("pad jump a\n") != std::string::npos && text.find("pad left left_stick_left\n") != std::string::npos);
    assert(text.find("axis move_x - key:A\naxis move_x + key:D\naxis move_x + pad:dpad_right\naxis move_x stick left_x\n") != std::string::npos);
    assert(text.find("axis move_y stick -left_y\n") != std::string::npos);
    kin::InputMap read;
    std::string error;
    assert(kin::parse_input_map(text, read, error) && read == map);
    assert(!kin::parse_input_map("axis move_x sideways key:A\n", read, error) && error.find("line 1") != std::string::npos);
    assert(!kin::parse_input_map("pad jump z\n", read, error));
    assert(kin::pad_control_name(kin::PadControl::RightTrigger) == "right_trigger");
}

// Local players: each reads their own controller (GamepadPlayers' slot), the
// keyboard as set_players says, with their own map when two share it; anyone
// reads every device; with no players set, player 0 has the keyboard and the
// controller.
void test_local_players() {
    kin::InputMap map;
    map.bind("jump", kin::Key::Space);
    map.bind("jump", kin::PadControl::A);
    map.set_axis({.name = "move_x",
                  .negative = {*kin::parse_binding_text("key:A")},
                  .positive = {*kin::parse_binding_text("key:D")},
                  .sticks = {{.axis = kin::PadAxis::LeftX}}});
    kin::Input input;
    input.set_map(map);
    kin::GamepadState first{.connected = true};
    kin::GamepadState second{.connected = true};
    input.set_gamepad(first); // what App gives: player 0's
    input.set_player_gamepad(0, first);
    input.set_player_gamepad(1, second);
    assert(input.player_gamepad(1).connected && !input.player_gamepad(2).connected && !input.player_gamepad(-1).connected);

    // Nobody set: player 0 has the keyboard and the controller; player 1 their own.
    second.set_button(kin::GamepadButton::A, true);
    input.set_player_gamepad(1, second);
    assert(input.pressed("jump") && input.pressed(-1, "jump") && input.pressed(1, "jump") && !input.pressed(0, "jump"));
    assert(input.pad_frame_pressed(kin::PadControl::A, 1) && input.pad_frame_pressed(kin::PadControl::A, -1) &&
           !input.pad_frame_pressed(kin::PadControl::A, 0) && !input.pad_frame_pressed(kin::PadControl::A));
    input.set_key_pressed(kin::Key::Space);
    assert(input.pressed(0, "jump") && input.pressed(1, "jump") && !input.pressed(2, "jump"));
    input.advance_step_edges();
    assert(!input.pressed(1, "jump") && input.held(1, "jump"));
    input.set_key_released(kin::Key::Space);
    second.set_button(kin::GamepadButton::A, false);
    input.set_player_gamepad(1, second);
    assert(input.released(1, "jump") && input.frame_released(1, "jump") && !input.released(2, "jump"));
    input.advance_step_edges();

    // Sticks per player; anyone: the furthest pushed.
    first.left_x = -1.0f;
    input.set_gamepad(first);
    input.set_player_gamepad(0, first);
    second.left_x = 0.6f;
    input.set_player_gamepad(1, second);
    assert(input.axis(0, "move_x") == -1.0f && std::abs(input.axis(1, "move_x") - 0.5f) < 1e-4f && input.axis(2, "move_x") == 0.0f);
    assert(input.axis("move_x") == -1.0f);
    assert(kin::binding_held(input, *kin::parse_binding_text("pad:left_stick_left"), 0) &&
           !kin::binding_held(input, *kin::parse_binding_text("pad:left_stick_left"), 1));
    assert(std::abs(kin::axis_value(input, *map.axis("move_x"), 1) - 0.5f) < 1e-4f);

    // Players set: the keyboard is player 1's now, and player 0 reads only their controller.
    input.set_players({{}, {.keyboard = true}});
    input.set_key_pressed(kin::Key::D);
    assert(input.axis(1, "move_x") == 1.0f && input.axis(0, "move_x") == -1.0f);
    input.set_key_pressed(kin::Key::Space);
    assert(input.pressed(1, "jump") && !input.pressed(0, "jump"));
    assert(kin::binding_pressed(input, *kin::parse_binding_text("key:Space"), 1) &&
           !kin::binding_pressed(input, *kin::parse_binding_text("key:Space"), 0) &&
           kin::binding_pressed(input, *kin::parse_binding_text("key:Space")));
    input.set_key_released(kin::Key::D);
    input.set_key_released(kin::Key::Space);
    input.advance_step_edges();

    // One keyboard, two players, each with their own map (WASD, the arrows).
    kin::InputMap wasd;
    wasd.set_axis({.name = "move_x", .negative = {*kin::parse_binding_text("key:A")}, .positive = {*kin::parse_binding_text("key:D")}});
    wasd.bind("fire", kin::Key::F);
    kin::InputMap arrows;
    arrows.set_axis({.name = "move_x", .negative = {*kin::parse_binding_text("key:Left")}, .positive = {*kin::parse_binding_text("key:Right")}});
    arrows.bind("fire", kin::Key::Enter);
    kin::Input shared;
    shared.set_players({{.keyboard = true, .map = wasd}, {.keyboard = true, .map = arrows}});
    shared.set_key_pressed(kin::Key::Left);
    shared.set_key_pressed(kin::Key::F);
    assert(shared.axis(0, "move_x") == 0.0f && shared.axis(1, "move_x") == -1.0f);
    assert(shared.pressed(0, "fire") && !shared.pressed(1, "fire"));
    assert(shared.axis("move_x") == -1.0f && shared.pressed("fire")); // anyone, through their maps
    shared.set_key_pressed(kin::Key::D);
    assert(shared.axis(0, "move_x") == 1.0f && shared.axis(1, "move_x") == -1.0f);

    // Nobody joined: the one controller is player 0's. Once player 1 has one of
    // their own (and it is what App gives as the controller), it is not.
    kin::Input lone;
    lone.set_map(map);
    kin::GamepadState pad{.connected = true};
    pad.set_button(kin::GamepadButton::A, true);
    lone.set_gamepad(pad);
    assert(lone.held(0, "jump") && !lone.held(1, "jump"));
    lone.set_player_gamepad(1, pad);
    assert(!lone.held(0, "jump") && lone.held(1, "jump") && lone.held("jump"));
}

// Touch: fingers down and up, the first the pointer; gestures as bindings
// (tap, double tap, long press, swipes, a two-finger tap); pinch and pan; a
// claimed finger is neither; the input file's touch lines.
void test_touch() {
    kin::InputMap map;
    map.bind("jump", kin::TouchControl::Tap);
    map.bind("zoom", kin::TouchControl::DoubleTap);
    map.bind("menu", kin::TouchControl::LongPress);
    map.bind("next", kin::TouchControl::SwipeRight);
    map.bind("back", kin::TouchControl::TwoFingerTap);
    kin::Input input;
    input.set_map(map);
    const auto step = [&] {
        input.advance_step_edges();
        input.begin_frame();
    };

    // A tap: down and up, still and quick. The finger is the pointer meanwhile.
    input.update_touch(10.0);
    input.set_touch_down(1, {100, 100}, 3);
    assert(input.touches().size() == 1 && input.touch(1) && input.touch(1)->down_at == 10.0);
    // The pointer is there at once; its press lands at the next frame start.
    assert(input.pointer_is_touch() && input.pointer_touch_active() && !input.mouse_held(kin::MouseButton::Left));
    assert((input.mouse_pos() == kin::Vec2f{100, 100}) && input.mouse_window() == 3 && !input.pressed("jump"));
    input.begin_frame();
    assert(input.mouse_held(kin::MouseButton::Left) && input.mouse_pressed(kin::MouseButton::Left));
    input.update_touch(10.1);
    input.set_touch_moved(1, {104, 101});
    input.set_touch_up(1);
    assert(input.pressed("jump") && input.frame_pressed("jump") && input.touch_pressed(kin::TouchControl::Tap));
    assert(!input.pressed("zoom") && input.mouse_released(kin::MouseButton::Left) && input.touches().empty());
    assert(input.touches_ended().size() == 1 && (input.touches_ended()[0].pos == kin::Vec2f{104, 101}));
    step();
    assert(!input.pressed("jump") && input.held("jump") && input.touches_ended().empty()); // held a step
    step();
    assert(input.released("jump") && !input.held("jump"));
    step();
    assert(!input.released("jump"));

    // Another tap soon after, near it: a double tap (and a tap).
    input.update_touch(10.3);
    input.set_touch_down(2, {110, 100});
    input.set_touch_up(2);
    assert(input.pressed("zoom") && input.pressed("jump"));
    step();
    // A third right after is a tap again, not another double tap.
    input.set_touch_down(3, {110, 100});
    input.set_touch_up(3);
    assert(input.pressed("jump") && !input.pressed("zoom"));
    step();

    // Held still: a long press, once, and no tap when it lifts.
    input.update_touch(20.0);
    input.set_touch_down(4, {50, 50});
    input.update_touch(20.4);
    assert(!input.pressed("menu"));
    input.update_touch(20.6);
    assert(input.pressed("menu"));
    step();
    input.update_touch(21.5);
    assert(!input.pressed("menu"));
    input.set_touch_up(4);
    assert(!input.pressed("jump"));
    step();

    // Quickly a long way right: a swipe, not a tap.
    input.update_touch(30.0);
    input.set_touch_down(5, {200, 200});
    input.update_touch(30.15);
    input.set_touch_moved(5, {320, 215});
    input.set_touch_up(5);
    assert(input.pressed("next") && !input.pressed("jump") && input.touch_pressed(kin::TouchControl::SwipeRight));
    step();
    // Slowly: not a swipe.
    input.set_touch_down(6, {200, 200});
    input.update_touch(31.0);
    input.set_touch_moved(6, {320, 200});
    input.set_touch_up(6);
    assert(!input.pressed("next"));
    step();

    // Two fingers: no pointer press (a pinch, not a click), their pinch and pan.
    input.update_touch(40.0);
    input.set_touch_down(7, {100, 100});
    input.begin_frame(); // the first one's press
    assert(input.mouse_held(kin::MouseButton::Left));
    input.set_touch_down(8, {200, 100});
    assert(!input.mouse_held(kin::MouseButton::Left) && !input.mouse_pressed(kin::MouseButton::Left) &&
           !input.mouse_released(kin::MouseButton::Left));
    input.set_touch_moved(8, {300, 100});
    assert(std::abs(input.touch_pinch() - 2.0f) < 1e-4f && std::abs(input.frame_touch_pinch() - 2.0f) < 1e-4f);
    assert((input.touch_pan() == kin::Vec2f{50, 0}));
    input.set_touch_up(7);
    input.set_touch_up(8);
    assert(!input.pressed("back") && !input.pressed("jump")); // they moved
    step();
    assert(input.touch_pinch() == 1.0f && (input.touch_pan() == kin::Vec2f{}));
    // Down and up together, still: a two-finger tap.
    input.update_touch(41.0);
    input.set_touch_down(9, {100, 100});
    input.set_touch_down(10, {140, 100});
    input.update_touch(41.1);
    input.set_touch_up(9);
    input.set_touch_up(10);
    assert(input.pressed("back") && !input.pressed("jump"));
    step();

    // Claimed by an on-screen control: let go without a click, no gesture.
    input.update_touch(50.0);
    input.set_touch_down(11, {10, 10});
    input.claim_touch(11);
    input.begin_frame();
    assert(input.touch(11)->claimed && !input.mouse_held(kin::MouseButton::Left) && !input.mouse_pressed(kin::MouseButton::Left));
    input.set_touch_up(11);
    assert(!input.pressed("jump") && !input.mouse_released(kin::MouseButton::Left));
    step();
    // A finger down while a claimed one is held is the pointer.
    input.set_touch_down(12, {10, 10});
    input.claim_touch(12);
    input.set_touch_down(13, {60, 60});
    input.begin_frame();
    assert(input.mouse_held(kin::MouseButton::Left) && (input.mouse_pos() == kin::Vec2f{60, 60}));
    input.set_touch_up(13);
    input.set_touch_up(12);
    step();

    // A tap within one frame: pressed at the next frame start, let go the one after.
    input.set_touch_down(14, {70, 70});
    input.set_touch_up(14);
    assert(!input.mouse_held(kin::MouseButton::Left) && input.pointer_touch_active());
    input.begin_frame();
    assert(input.mouse_held(kin::MouseButton::Left) && input.mouse_frame_pressed(kin::MouseButton::Left));
    input.begin_frame();
    assert(!input.mouse_held(kin::MouseButton::Left) && input.mouse_frame_released(kin::MouseButton::Left) &&
           !input.pointer_touch_active());
    step();

    // Written and read.
    const std::string text = kin::serialize_input_map(map);
    assert(text.find("touch jump tap\n") != std::string::npos && text.find("touch back two_finger_tap\n") != std::string::npos);
    kin::InputMap read;
    std::string error;
    assert(kin::parse_input_map(text, read, error) && read == map);
    assert(!kin::parse_input_map("touch jump wave\n", read, error) && error.find("line 1") != std::string::npos);
    assert(kin::binding_text(*kin::parse_binding_text("touch:swipe_left")) == "touch:swipe_left");
    assert(kin::binding_name({.device = kin::InputBindingDevice::Touch, .code = 2}) == "long_press");
}

int main() {
    test_gamepad_bindings_and_axes();
    test_touch();
    test_local_players();
    // This CPU/event-injection suite creates several App lifetimes. SDL_Quit
    // resets hints between them, so retain the headless driver in the process
    // environment even when GPU CI exports X11 for the separate 3D tests.
    const auto driver_set = SDL_setenv_unsafe("SDL_VIDEO_DRIVER", "dummy", 1);
    assert(driver_set == 0);
    test_logging();
    test_log_file_bound();
    test_user_data_dir_environment();
    test_frame_time_snapper();
    test_window_area_at();
    // Its own App, before the one below: each App inits and quits SDL.
    test_mouse_wheel_reaches_one_step();
    test_close_held();
    test_max_fps_default();
    test_app_events();
    test_mouse_motion_reaches_one_step();

    kin::App app{{.mode = kin::AppMode::Headless}};

    kin::Window& first = app.create_window({
        .title = "first",
        .width = 320,
        .height = 180,
        .hidden = true,
        .borderless = true,
    });

    kin::Window& second = app.create_window({
        .title = "second",
        .width = 160,
        .height = 90,
        .hidden = true,
    });

    assert(app.window_count() == 2);
    assert(app.open_window_count() == 2);
    assert(first.id() != 0);
    assert(second.id() != 0);
    assert(first.id() != second.id());
    assert(first.borderless());
    first.set_chrome({.drag = {{0, 0, 320, 30}}, .exclude = {}, .resize_border = 4});
    first.set_chrome({.drag = {}, .exclude = {}, .resize_border = 0}); // replaced, hit test kept
    assert(!second.borderless());
    assert((first.pixel_size() == kin::Vec2i{320, 180}));
    assert(first.display_scale() > 0);
    first.set_minimum_size({160, 90});
    assert(app.find_window(first.id()) == &first);
    assert(app.find_window(second.id()) == &second);

    first.request_close();
    assert(first.close_requested());
    assert(app.open_window_count() == 1);

    kin::InputMap map;
    map.bind("confirm", kin::Key::Enter);
    map.bind("confirm", kin::MouseButton::Left);
    map.bind("move_left", {kin::Key::A, kin::Key::Left});
    map.bind("copy", kin::Key::C, kin::KeyModifiers::Ctrl);

    const auto actions = map.actions();
    assert(actions.size() == 3);
    assert(actions[0].name == "confirm");
    assert(actions[0].bindings.size() == 2);
    assert(actions[0].bindings[0].device == kin::InputBindingDevice::Key);
    assert(actions[0].bindings[0].code == static_cast<kin::i32>(kin::Key::Enter));
    assert(kin::binding_name(actions[0].bindings[0]) == "Enter");
    assert(kin::binding_name(actions[0].bindings[1]) == "MouseLeft");
    assert(actions[1].name == "copy");
    assert(actions[1].bindings.size() == 1);
    assert(actions[1].bindings[0].modifiers == kin::KeyModifiers::Ctrl);
    assert(actions[2].name == "move_left");
    assert(actions[2].bindings.size() == 2);
    assert(kin::binding_name(actions[2].bindings[0]) == "A");
    assert(kin::binding_name(actions[2].bindings[1]) == "Left");

    const std::filesystem::path input_path = std::filesystem::temp_directory_path() / "kin-platform-input.kininput";
    std::vector<kin::LogEvent> input_events;
    kin::set_logger_config({
        .min_level = kin::LogLevel::Debug,
        .sdl_sink = false,
        .memory_events = &input_events,
    });
    assert(kin::save_input_map(map, input_path));
    const kin::InputMap loaded_map = kin::load_input_map(input_path);
    bool saw_save = false;
    bool saw_load = false;
    bool saw_bind = false;
    for (const kin::LogEvent& event : input_events) {
        saw_save = saw_save || (event.category == "input" && event.message == "input map saved");
        saw_load = saw_load || (event.category == "input" && event.message == "input map loaded");
        saw_bind = saw_bind || (event.category == "input" && event.message == "input binding added");
    }
    assert(saw_save);
    assert(saw_load);
    assert(saw_bind);
    kin::set_logger_config({.sdl_sink = false});
    const auto loaded_actions = loaded_map.actions();
    assert(loaded_actions.size() == 3);
    assert(loaded_actions[0].name == "confirm");
    assert(loaded_actions[0].bindings.size() == 2);
    assert(kin::binding_name(loaded_actions[0].bindings[0]) == "Enter");
    assert(kin::binding_name(loaded_actions[0].bindings[1]) == "MouseLeft");
    assert(loaded_actions[1].name == "copy");
    assert(loaded_actions[1].bindings[0].modifiers == kin::KeyModifiers::Ctrl);
    assert(loaded_actions[2].name == "move_left");
    assert(kin::binding_name(loaded_actions[2].bindings[0]) == "A");
    assert(kin::binding_name(loaded_actions[2].bindings[1]) == "Left");

    kin::InputActionContext global{"global"};
    global.add("quit", "Quit");
    kin::InputActionContext menu{"menu"};
    menu.add("confirm", "Confirm");
    menu.add("quit", "Back");
    global.include(menu);

    const auto flattened = global.flattened_actions();
    assert(flattened.size() == 2);
    assert(flattened[0].name == "quit");
    assert(flattened[0].label == "Back");
    assert(flattened[1].name == "confirm");

    const auto available = global.resolve(map);
    assert(available.size() == 2);
    assert(available[0].name == "quit");
    assert(available[0].bindings.empty());
    assert(available[1].name == "confirm");
    assert(available[1].bindings.size() == 2);

    app.input().set_map(map);
    app.input().set_action_pressed("confirm");
    kin::Input keypad;
    keypad.bind("install",kin::Key::KeypadEnter);
    keypad.set_action_pressed("install");
    assert(keypad.frame_pressed(kin::Key::KeypadEnter));
    keypad.advance_step_edges();
    assert(keypad.frame_pressed("install"));
    assert(kin::binding_name(keypad.map().bindings("install")->front())=="KeypadEnter");
    keypad.begin_frame();
    assert(!keypad.frame_pressed("install"));
    assert(app.input().pressed("confirm"));
    app.input().unbind("confirm");
    assert(!app.input().pressed("confirm"));

    app.input().set_map(map);
    app.input().begin_frame();
    app.input().set_action_pressed("copy");
    assert(app.input().modifier_held(kin::KeyModifiers::Ctrl));
    assert(app.input().pressed("copy"));
    assert(app.input().frame_pressed("copy"));
    app.input().begin_frame();
    assert(!app.input().pressed("copy"));
    // A per-frame edge lives exactly one rendered frame: begin_frame clears it so a
    // press read by ui2 in render() (which runs every frame) fires once, not once per
    // frame. (begin_frame(bool) is private/App-only, so this covers the public path.)
    assert(!app.input().frame_pressed("copy"));
    app.input().set_clipboard_text("copied");
    assert(app.input().clipboard_text() == "copied");

    // Mid-frame keyboard advance (run between the first fixed step and render)
    // consumes only the STICKY keyboard edge (pressed(), read by update). The
    // per-frame keyboard edge (frame_pressed(): text-field backspace/arrows/enter
    // read in render) and all mouse/text edges MUST survive to render. Regression:
    // clearing the frame edge dropped ~half of render-time keystrokes, and clearing
    // the mouse edge dropped ~half of clicks.
    app.input().begin_frame();
    app.input().set_action_pressed("copy");
    app.input().set_mouse_pressed(kin::MouseButton::Left);
    assert(app.input().pressed("copy"));
    assert(app.input().frame_pressed("copy"));
    assert(app.input().mouse_frame_pressed(kin::MouseButton::Left));
    app.input().advance_step_edges();
    assert(!app.input().pressed("copy"));                                    // sticky consumed (update)
    assert(app.input().frame_pressed("copy"));                              // frame edge survives (render)
    assert(app.input().mouse_frame_pressed(kin::MouseButton::Left));         // mouse preserved (render)
    app.input().begin_frame();
    assert(!app.input().frame_pressed("copy"));                             // cleared next frame
    assert(!app.input().mouse_frame_pressed(kin::MouseButton::Left));        // cleared next frame

    // Browser-driven frames use the same accumulator as App::run, without
    // sleeping or leaving stack-owned state in an asynchronous callback.
    {
        kin::App driven{{.mode = kin::AppMode::Headless,
                         .fixed_dt = 0.125f,
                         .max_frame_time = 0.5f,
                         .max_steps = 2,
                         .snap_tolerance = 0}};
        int updates = 0, renders = 0;
        driven.start_loop(
            [&](kin::f32 dt) {
                assert(dt == 0.125f);
                ++updates;
            },
            [&](kin::f32) { ++renders; });
        assert(driven.step_loop(0.3125f));
        assert(updates == 2 && renders == 1 && driven.frame_stats().alpha == 0.5f);
        driven.step_loop(0.03125f);
        assert(updates == 2 && renders == 2 && driven.frame_stats().alpha == 0.75f);
        driven.step_loop(1.0f);
        assert(updates == 4 && driven.frame_stats().hit_max_steps && driven.frame_stats().alpha == 0);
        driven.set_time_scale(0);
        driven.step_loop(0.25f);
        assert(updates == 4);
        driven.quit();
        assert(!driven.step_loop(0.25f) && renders == 4);
        driven.set_time_scale(1);
        driven.start_loop(
            [&](kin::f32) {
                ++updates;
                driven.quit();
            },
            [&](kin::f32) { ++renders; });
        assert(!driven.step_loop(0.125f) && updates == 5 && renders == 4);
    }

    int completed_renders = 0;
    app.run_for(2, [&app](kin::f32 dt, kin::i32 frame) {
        assert(dt > 0.0f);
        assert(frame >= 0);
        assert(app.frame_stats().update_steps == 1);
    }, [&](kin::f32 alpha) {
        assert(alpha == 1 && app.frame_stats().alpha == 1);
        ++completed_renders;
    });
    assert(completed_renders == 2);

    return 0;
}
