#pragma once

#include <string>

namespace CLI { class App; }

namespace honor {
void add_touch_commands(CLI::App& app, bool background);
void stop_touchpad_listener() noexcept;
void check_touchpad();
std::string touchpad_diagnostics();
}
