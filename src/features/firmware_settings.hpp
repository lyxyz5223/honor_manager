#pragma once

#include <cstdint>
#include <optional>

namespace honor {

enum class FirmwareSetting { backlight, lid_power_on, fn_lock, performance };
enum class Confirmation { read_back, acknowledged };
enum class HunterTarget : std::uint8_t { smart = 0, performance = 1, hunter = 3 };

inline bool performance_power_ready(std::optional<bool> on_ac, std::optional<int> battery_percent)
{
    return on_ac == true && battery_percent && *battery_percent >= 20;
}

std::uint8_t read_setting(FirmwareSetting setting);
Confirmation write_setting(FirmwareSetting setting, std::uint8_t value);
bool supports_hunter_experiment();
void write_hunter_experiment(HunterTarget mode, bool adapter_confirmed, bool from_smart);
std::optional<unsigned> read_hunter_fan_preset();
void write_hunter_fan_preset(unsigned level, bool adapter_confirmed, bool original_200w_confirmed);
unsigned read_backlight_timeout();
void write_backlight_timeout(unsigned seconds);

}
