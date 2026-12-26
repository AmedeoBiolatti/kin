#pragma once

#include <functional>
#include <kin/core/types.hpp>
#include <kin/platform/app.hpp>
#include <kin/platform/input.hpp>
#include <kin/renderer/renderer2d.hpp>
#include <filesystem>
#include <memory>
#include <optional>
#include <string_view>

namespace kin {

class Window;
struct FrameContext;

struct WindowedAppConfig {
    std::string_view title = "Kin";
    i32 width = 1280;
    i32 height = 720;
    i32 logical_width = 0;
    i32 logical_height = 0;
    bool integer_scale = false;
    // The renderer's colour space (Renderer2D::set_color_space), set before
    // any scene loads a texture.
    ColorSpace color_space = ColorSpace::Gamma;
    bool hdr = false;
    AppMode mode = AppMode::Windowed;
    f32 fixed_dt = default_fixed_dt;
    f32 max_frame_time = 0.25f;
    i32 max_steps = 8;
    // Each frame waits for the display: no tearing, and no more frames than it shows. Off in development builds, whose
    // speed is measured; Renderer2D::set_vsync changes it while the game runs.
#if defined(KIN_SHIPPING)
    bool vsync = true;
#else
    bool vsync = false;
#endif
#ifdef KIN_EXPERIMENTAL_VULKAN_ACCESS
    // Request optional native Vulkan ray queries before any scene creates meshes.
    bool native_ray_query = false;
#endif
    bool yield_when_unpaced = true;
    // Most frames a second (0: the system's default: no cap, 60 on a phone; see AppConfig::max_fps).
    f32 max_fps = 0.0f;
    // The same while its window is minimized or covered (see AppConfig::unseen_max_fps).
    f32 unseen_max_fps = 20.0f;
    // Frame times this near whole fixed steps count as whole (see AppConfig).
    f32 snap_tolerance = 0.001f;
    i32 max_frames = 0;
    bool resizable = false;
    bool maximized = false;
    bool fullscreen = false;
    bool hidden = false;
    bool borderless = false;
    bool high_pixel_density = false;
    // Draw only when something changes (see AppConfig::wait_for_events).
    bool wait_for_events = false;
    // While waiting, wake at least this often anyway (0: never; an app with
    // nothing that changes unseen, such as a file watcher, needs no waking).
    f32 max_idle_wait = 0.5f;
    std::optional<InputMap> input_map;
    // A PNG (read through the content layer) for the window's icon; none: the system's.
    std::filesystem::path icon;
    // Called after the loop exits while the renderer and its device are still
    // alive. Scene runtimes use this to release scene-owned GPU/SDL resources.
    std::function<void(FrameContext&)> shutdown;
    // Called as the system sends the app an AppEvent (App::on_app_event): to
    // the background, back, short of memory, ending. Scene runtimes give it to
    // their scenes (Scene::on_app_background and the rest).
    std::function<void(FrameContext&, AppEvent)> app_event;
};

struct FrameContext {
    App& app;
    Window& window;
    Renderer2D& renderer;
    Input& input;
    f32 dt = 0.0f;
    f32 alpha = 0.0f;
};

using FrameUpdate = std::function<void(FrameContext&)>;
using FrameRender = std::function<void(FrameContext&)>;

// Owns window/renderer/callback state across caller-driven frames. References
// captured by game callbacks must remain valid until finish() or destruction.
// Native run_windowed_app is the synchronous adapter for this same session.
class WindowedAppSession {
public:
    WindowedAppSession(WindowedAppConfig config, FrameUpdate update, FrameRender render);
    ~WindowedAppSession();
    WindowedAppSession(const WindowedAppSession&) = delete;
    WindowedAppSession& operator=(const WindowedAppSession&) = delete;
    bool step(f32 elapsed_seconds);
    void run();
    void finish();
    App& app();
    Window& window();
    Renderer2D& renderer();

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};

void run_windowed_app(const WindowedAppConfig& config, FrameUpdate update, FrameRender render);

} // namespace kin
