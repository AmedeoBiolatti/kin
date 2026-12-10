#pragma once

#include <string_view>

namespace kin {

class Window;

// Tells the player, in the system's message box, that the game cannot start or
// cannot go on, and waits until they close it. Shown in front of `window` when
// one is given. Not shown where nobody could close it: under SDL's dummy or
// offscreen video driver, or when KIN_NO_ERROR_DIALOG is set (automated runs of
// a build made for players). True when it was shown.
//
// run_scene_app shows one in shipping builds (KIN_SHIPPING) when a windowed
// game stops on an error, or cannot draw the 3D it asks for.
bool show_error_dialog(std::string_view title, std::string_view text, const Window* window = nullptr);

// Makes std::terminate (an exception nothing caught, one thrown while another
// unwinds) log why the game ends, with the exception's message when there is
// one, before the handler that was there before runs (the default aborts).
// Installing again changes nothing. run_scene_app installs it.
void install_terminate_logging();

} // namespace kin
