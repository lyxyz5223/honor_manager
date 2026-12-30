#pragma once

#include "ipc/local_server.hpp"

namespace CLI { class App; }

namespace honor {
void add_display_commands(CLI::App& app, bool background);
void release_display_overrides();
ipc::Fields display_snapshot(unsigned external_index, bool include_choices = true);
}
