#pragma once

namespace CLI { class App; }

namespace honor {
void add_audio_commands(CLI::App& app, bool background);
void stop_audio_sync() noexcept;
bool audio_sync_active() noexcept;
}
