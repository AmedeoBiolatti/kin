#pragma once

#include <kin/core/types.hpp>
#include <kin/platform/gamepad.hpp>
#include <kin/platform/input.hpp>
#include <kin/platform/window_types.hpp>

#include <functional>
#include <memory>
#include <string_view>
#include <vector>

union SDL_Event;

namespace kin {

class Window;

enum class AppMode {
    Windowed,
    Headless,
};

// Default fixed-timestep duration (60 Hz) shared by the app/runtime configs and
// their run-loop fallbacks.
inline constexpr f32 default_fixed_dt = 1.0f / 60.0f;

// A phone's frame rate unless the game sets one (AppConfig::max_fps): a 60 Hz
// game on a 120 Hz screen would draw each picture twice, as 2D scenes do not
// move between steps, at twice the cost in battery and heat. A game that wants
// the display's whole rate sets it (App::set_max_fps(120)).
inline constexpr f32 phone_max_fps = 60.0f;

struct AppConfig {
    AppMode mode = AppMode::Windowed;
    f32 fixed_dt = default_fixed_dt;
    f32 max_frame_time = 0.25f;
    i32 max_steps = 8;
    bool vsync = false;
    bool yield_when_unpaced = true;
    // Most frames a second a windowed run draws (0: the system's default: no
    // cap on a desktop, phone_max_fps on a phone). Frames are paced to
    // deadlines, so the rate holds without drift; headless runs ignore it. On
    // a phone the display is asked to run at it (Window::hint_frame_rate).
    f32 max_fps = 0.0f;
    // Most frames a second while the player can see none of its windows
    // (minimized, or covered where the system says so): it goes on, for a
    // game that others play in, at less cost. More where the fixed steps
    // need it to keep up (max_steps a frame); 0: as if seen. A window made
    // hidden counts as seen.
    f32 unseen_max_fps = 20.0f;
    // A frame time within this many seconds of a whole number of fixed steps
    // counts as exactly that many (0: off): see FrameTimeSnapper.
    f32 snap_tolerance = 0.001f;
    // Draw only when something may have changed: after input or a window event
    // (and two frames more, for hover that resolves a frame late), or when asked
    // with App::request_redraw, instead of every frame. For tools and editors,
    // which would otherwise keep the CPU and GPU busy while nobody touches them.
    // Each frame drawn runs one fixed step. Ignored by headless runs.
    bool wait_for_events = false;
    // While waiting, wake at least this often anyway (0: never), so work that
    // sends no event, such as a file watcher or an asset load, still shows.
    f32 max_idle_wait = 0.5f;
};

// Snaps measured frame times to whole fixed steps, so ordinary jitter (a frame
// of 16.5 or 16.9 ms at 60 steps a second) runs one step every frame instead
// of sometimes 0 and then 2, which shows as judder in what update() moves.
// The time snapped away is kept as a debt and paid back a whole step at a
// time once it adds up to one (a display at 59.94 Hz still drops a step every
// 17 s), so game time keeps up with real time. Frames not near a whole number
// of steps (hitches, unpaced frames shorter than a step) pass unchanged.
class FrameTimeSnapper {
public:
    // How much time to add to the step accumulator for a frame of `frame_time`.
    f32 advance(f32 frame_time, f32 fixed_dt, f32 tolerance);
    // Forgets the debt (after the accumulator itself was dropped).
    void reset() { _debt = 0.0; }
    f64 debt() const { return _debt; }

private:
    f64 _debt = 0.0; // seconds of real time not yet counted (negative: counted ahead)
};

struct AppFrameStats {
    f32 raw_frame_time = 0.0f;
    f32 clamped_frame_time = 0.0f;
    f32 accumulator_before_update = 0.0f;
    f32 accumulator_after_update = 0.0f;
    f32 alpha = 0.0f;
    // Fixed steps run this frame. Inside update() it counts the step being run, so 1
    // means the first step of the frame (under both App::run and App::run_for).
    i32 update_steps = 0;
    bool hit_max_steps = false;
    f32 pacing_wait = 0.0f; // seconds slept after the previous frame to hold max_fps
    f32 snapped_frame_time = 0.0f; // what the accumulator was given (FrameTimeSnapper)
    f32 idle_wait = 0.0f; // seconds waited for an event before this frame (wait_for_events)
};

// What the system does to the whole app (phones, mainly: the desktop sends
// none of these), given to App::on_app_event as it happens.
enum class AppEvent : u8 {
    // The app is leaving the screen (home button, another app, screen off) and
    // then stops until it returns, if it does: the system may end it without
    // asking while it is away. Save what the player would lose here; the frame
    // goes on after this, and only then does the app stop.
    Background,
    // Back on the screen after Background.
    Foreground,
    // The system is short of memory: drop caches that can be made again.
    LowMemory,
    // The system is ending the app (after Background): the loop stops at once,
    // even with closing held (hold_close).
    Terminating,
};

std::string_view app_event_name(AppEvent event);

class App {
public:
    explicit App(AppConfig config = {});
    ~App();

    App(const App&) = delete;
    App& operator=(const App&) = delete;

    Window& create_window(const WindowConfig& config = {});
    Window* find_window(WindowId id);
    const Window* find_window(WindowId id) const;

    i32 window_count() const;
    i32 open_window_count() const;

    Input& input() { return _input; }
    const Input& input() const { return _input; }

    void run(std::function<void(f32 dt)> update, std::function<void(f32 alpha)> render);
    // Caller-driven loop (e.g. requestAnimationFrame). Own callbacks and all
    // referenced game state until the loop stops. step_loop never sleeps.
    void start_loop(std::function<void(f32 dt)> update, std::function<void(f32 alpha)> render);
    bool step_loop(f32 elapsed_seconds);
    void run_for(i32 frames, std::function<void(f32 dt, i32 frame)> update);
    void run_for(i32 frames,
                 std::function<void(f32 dt, i32 frame)> update,
                 std::function<void(f32 alpha)> render);
    void quit() { _running = false; }

    // Closing the last window (or the system asking the app to quit) asks the
    // app first while held: the app goes on, close_asked() turns true, and the
    // app quits (quit()) or stays (forget_close()), e.g. after asking about
    // unsaved work. Not held (the default), the app stops at once.
    void hold_close(bool held) { _hold_close = held; }
    // Game controllers opened (the first one SDL finds, now and when one is
    // plugged in), their state given to input() each frame: what actions and
    // axes bound to a controller read. Once is enough; later calls do nothing.
    void open_gamepads();
    bool gamepads_open() const { return _gamepads != nullptr; }
    Gamepads* gamepads() { return _gamepads.get(); }
    bool close_asked() const { return _close_asked; }
    void forget_close() { _close_asked = false; }

    // Called on the app's thread when an AppEvent arrives, before the rest of
    // that frame (its fixed steps may not run); one handler, replaced by the next.
    void on_app_event(std::function<void(AppEvent)> handler) { _app_event = std::move(handler); }
    // Between Background and Foreground: the app is not on the screen, so it
    // neither steps nor draws.
    bool in_background() const { return _in_background; }

    bool running() const { return _running; }
    bool headless() const { return _config.mode == AppMode::Headless; }
    const AppFrameStats& frame_stats() const { return _frame_stats; }

    // Real-time pacing multiplier for the windowed fixed-timestep loop: scales
    // how fast wall-clock time feeds the step accumulator (0.5x/1x/2x/...),
    // WITHOUT changing fixed_dt or the per-step contents. Determinism is
    // unaffected (the headless run_for path ignores this entirely). Effective
    // fast-forward is bounded by max_steps. Clamped to >= 0.
    // The frame rate cap (0: none); a game's settings may change it at any
    // time. Set to 0, it is the system's default (AppConfig::max_fps).
    f32 max_fps() const { return _max_fps; }
    void set_max_fps(f32 fps);

    // Whether presenting waits for the display (AppConfig::vsync), which then
    // paces the loop. run_windowed_app keeps it as Renderer2D::vsync says;
    // change it there (Renderer2D::set_vsync).
    bool vsync() const { return _config.vsync; }
    void set_vsync(bool on) { _config.vsync = on; }

    // Draw only when something changes (see AppConfig::wait_for_events).
    bool waits_for_events() const { return _wait_for_events; }
    void set_wait_for_events(bool enabled) { _wait_for_events = enabled; }
    // While waiting for events, draw another frame within `seconds` (0: next)
    // though nothing happens. Asks for one frame: something that animates asks
    // again each frame until it is done.
    void request_redraw(f32 seconds = 0.0f);

    f32 time_scale() const { return _time_scale; }
    void set_time_scale(f32 scale) { _time_scale = scale > 0.0f ? scale : 0.0f; }

private:
    void pump_events();
    bool unseen() const;
    void app_event(AppEvent event);
    static bool watch_app_events(void* userdata, ::SDL_Event* event); // an SDL_EventFilter
    void handle_window_close(WindowId window_id);

    AppConfig _config;
    std::vector<std::unique_ptr<Window>> _windows;
    Input _input;
    AppFrameStats _frame_stats{};
    f32 _time_scale = 1.0f;
    f32 _max_fps = 0.0f;
    std::function<void(f32)> _update;
    std::function<void(f32)> _render;
    f32 _accumulator = 0.0f;
    FrameTimeSnapper _snapper;
    bool _advance_input = true;

    void pace_frame(u64& next_frame_ns);
    bool wait_for_change();
    bool _running = false;
    bool _hold_close = false;
    std::function<void(AppEvent)> _app_event;
    bool _in_background = false;
    bool _forget_elapsed = false; // the next frame's time is time away, not play
    std::unique_ptr<Gamepads> _gamepads;
    bool _close_asked = false;
    bool _wait_for_events = false;
    f32 _redraw_in = -1.0f; // the soonest request_redraw() this frame; < 0: none
    i32 _settle_frames = 0; // frames still to draw after an event before waiting again
    f32 _idle_wait = 0.0f;
};

} // namespace kin
