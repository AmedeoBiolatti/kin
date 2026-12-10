#include <kin/platform/error_dialog.hpp>

#include <kin/platform/log.hpp>
#include <kin/platform/window.hpp>

#include <SDL3/SDL.h>

#include <atomic>
#include <cstdlib>
#include <exception>
#include <string>

namespace kin {

namespace {

// Message boxes do not wrap (SDL's own X11 box, zenity with --no-wrap): a line longer than width is broken at its
// last space that fits (or at width, when it has none). Shorter lines, and their indentation, are kept.
std::string wrap_lines(std::string_view text, std::size_t width = 72) {
    std::string out;
    while (!text.empty()) {
        const std::size_t newline = text.find('\n');
        std::string_view line = text.substr(0, newline);
        text = newline == std::string_view::npos ? std::string_view{} : text.substr(newline + 1);
        while (line.size() > width) {
            std::size_t cut = line.rfind(' ', width);
            if (cut == std::string_view::npos || cut == 0) {
                cut = width;
            }
            out.append(line.substr(0, cut)).push_back('\n');
            line.remove_prefix(cut);
            while (!line.empty() && line.front() == ' ') {
                line.remove_prefix(1);
            }
        }
        out.append(line);
        if (newline != std::string_view::npos) {
            out.push_back('\n');
        }
    }
    return out;
}

} // namespace

bool show_error_dialog(std::string_view title, std::string_view text, const Window* window) {
    if (const char* quiet = std::getenv("KIN_NO_ERROR_DIALOG"); quiet && quiet[0] != '\0' && quiet[0] != '0') {
        return false;
    }
    const char* driver = SDL_GetCurrentVideoDriver();
    if (!driver) {
        driver = std::getenv("SDL_VIDEO_DRIVER");
    }
    if (driver && (std::string_view{driver} == "dummy" || std::string_view{driver} == "offscreen")) {
        return false;
    }
    SDL_Window* parent = window ? static_cast<SDL_Window*>(window->native_handle()) : nullptr;
    const std::string title_text{title};
    const std::string body = wrap_lines(text);
    if (!SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title_text.c_str(), body.c_str(), parent)) {
        KIN_LOG_WARN_F("runtime", "error dialog not shown", (LogFields{{.name = "error", .value = SDL_GetError()}}));
        return false;
    }
    return true;
}

namespace {

std::terminate_handler g_previous_terminate = nullptr;
std::atomic<bool> g_terminate_installed{false};

[[noreturn]] void log_terminate() {
    std::string why = "no exception";
    if (const std::exception_ptr error = std::current_exception()) {
        try {
            std::rethrow_exception(error);
        } catch (const std::exception& e) {
            why = e.what();
        } catch (...) {
            why = "an exception that is not a std::exception";
        }
    }
    KIN_LOG_ERROR_F("runtime", "the game ended: std::terminate", (LogFields{{.name = "error", .value = why}}));
    if (g_previous_terminate) {
        g_previous_terminate();
    }
    std::abort();
}

} // namespace

void install_terminate_logging() {
    if (g_terminate_installed.exchange(true)) {
        return;
    }
    g_previous_terminate = std::set_terminate(log_terminate);
}

} // namespace kin
