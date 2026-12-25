#pragma once

#include <cstdint>
#include <optional>

namespace honor {

enum class FirmwareSetting { backlight, lid_power_on, fn_lock, performance };
enum class Confirmation { read_back, acknowledged };

std::uint8_t read_setting(FirmwareSetting setting);
Confirmation write_setting(FirmwareSetting setting, std::uint8_t value);
bool supports_hunter_experiment();
void write_hunter_experiment(bool enable, bool adapter_confirmed);
std::optional<unsigned> read_hunter_fan_preset();
void write_hunter_fan_preset(unsigned level, bool adapter_confirmed, bool original_200w_confirmed);
unsigned read_backlight_timeout();
void write_backlight_timeout(unsigned seconds);

}
