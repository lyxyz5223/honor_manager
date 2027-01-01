#include "features/firmware_settings.hpp"
#include "features/sensors.hpp"
#include "hardware/honor_wmi.hpp"
#include "hardware/machine_model.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <thread>

namespace honor {
namespace {

constexpr std::array<std::uint8_t, 5> hunter_fan_presets{0xAA, 0xAB, 0xAC, 0xAD, 0xA0};

// Command IDs and values follow the two reference projects in refs/.
struct Commands {
    std::uint64_t read;
    std::uint64_t write;
};

Commands commands(FirmwareSetting setting)
{
    switch (setting) {
    case FirmwareSetting::backlight: return {0x1306, 0x1406};
    case FirmwareSetting::lid_power_on: return {0x1E06, 0x1D06};
    case FirmwareSetting::fn_lock: return {0x0604, 0x0704};
    case FirmwareSetting::performance: return {0x0E04, 0x0F04};
    }
    throw std::logic_error("Unknown firmware setting");
}

std::uint64_t with_value(std::uint64_t command, unsigned value)
{
    return command | (static_cast<std::uint64_t>(value) << 16);
}

std::uint8_t read_value(HonorWmiSession& session, std::uint64_t command)
{
    const auto response = session.call(command);
    if (response.size() < 2) {
        throw HardwareError(ExitCode::failure, "Firmware response is missing the setting value");
    }
    return response[1];
}

void check_performance_change(HonorWmiSession& session, std::uint8_t target)
{
    if (read_value(session, commands(FirmwareSetting::performance).read) == 3) {
        throw HardwareError(ExitCode::unsupported, "HUNTER mode is active");
    }
    if (target == 0) return;

    const auto status = read_power();
    if (status.on_ac != true || (status.battery_percent && *status.battery_percent < 20)) {
        throw HardwareError(ExitCode::failure,
                            "Performance mode requires AC power and at least 20% battery charge");
    }
}

void require_hunter_model()
{
    if (!supports_hunter_experiment()) {
        throw HardwareError(ExitCode::unsupported, "HUNTER controls require DRA-XX, SKU C233, BIOS 1.14 or newer");
    }
}

void require_hunter_power()
{
    const auto power = read_power();
    if (power.on_ac != true || !power.battery_percent || *power.battery_percent < 20) {
        throw HardwareError(ExitCode::failure, "HUNTER controls require AC power and a known charge of at least 20%");
    }
}

void require_adapter_confirmation(bool confirmed)
{
    if (!confirmed) {
        throw HardwareError(ExitCode::usage, "Confirm the supported HONOR power adapter with --confirm-oem-adapter");
    }
}

Confirmation write_backlight(HonorWmiSession& session, std::uint8_t value)
{
    const auto command = commands(FirmwareSetting::backlight).write;
    try {
        session.write(with_value(command, value));
        return Confirmation::read_back;
    } catch (const FirmwareError& error) {
        if (error.status != 1) throw;
    }

    session.write(with_value(command, 0x10));
    // Auto is a mode, not one of the brightness levels on the fallback path.
    if (value == 0x10) return Confirmation::read_back;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    try {
        session.write(with_value(0x1506, (value - 2) * 50));
    } catch (const HardwareError& error) {
        throw HardwareError(ExitCode::write_unconfirmed,
                            std::string("Backlight switched to auto mode, but setting brightness failed: ") +
                                error.what());
    }
    // The mode query returns "auto" for all three levels on this path.
    return Confirmation::acknowledged;
}

}

std::uint8_t read_setting(FirmwareSetting setting)
{
    HonorWmiSession session;
    return read_value(session, commands(setting).read);
}

Confirmation write_setting(FirmwareSetting setting, std::uint8_t value)
{
    HonorWmiSession session;
    const auto command = commands(setting);
    if (setting == FirmwareSetting::backlight) {
        if (write_backlight(session, value) == Confirmation::acknowledged) {
            return Confirmation::acknowledged;
        }
    } else {
        if (setting == FirmwareSetting::performance) check_performance_change(session, value);
        session.write(with_value(command.write, value));
    }

    std::uint8_t observed;
    try {
        observed = read_value(session, command.read);
    } catch (const HardwareError& error) {
        throw HardwareError(ExitCode::write_unconfirmed,
                            std::string("Firmware accepted the write, but readback failed: ") + error.what());
    }
    if (observed != value) {
        throw HardwareError(ExitCode::write_unconfirmed,
                            "Firmware readback differs from the requested setting (raw value " +
                                std::to_string(observed) + ")");
    }
    return Confirmation::read_back;
}

bool supports_hunter_experiment()
{
    return is_dra_c233_supported_bios();
}

void write_hunter_experiment(HunterTarget mode, bool adapter_confirmed, bool from_smart)
{
    const bool entering = mode == HunterTarget::hunter;
    if (entering) require_adapter_confirmation(adapter_confirmed);
    require_hunter_model();

    HonorWmiSession session;
    const auto command = commands(FirmwareSetting::performance);
    const auto current = static_cast<HunterTarget>(read_value(session, command.read));
    if (current == mode) return;
    const bool valid_source = entering ? current == HunterTarget::performance ||
                                         (from_smart && current == HunterTarget::smart) :
                                         current == HunterTarget::hunter;
    if (!valid_source) {
        throw HardwareError(ExitCode::usage, entering ?
            "Start in high performance mode, or use --from-smart to enter HUNTER directly from smart mode" :
            "Start in HUNTER mode before applying the experimental exit");
    }
    require_hunter_power();

    const auto target = static_cast<std::uint8_t>(mode);
    session.write(with_value(command.write, target));
    auto observed = static_cast<std::uint8_t>(current);
    try {
        for (const auto delay : {100, 250, 500}) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            observed = read_value(session, command.read);
            if (observed == target) return;
        }
    } catch (const HardwareError& error) {
        throw HardwareError(ExitCode::write_unconfirmed,
                            std::string("HUNTER mode readback failed after the write: ") + error.what());
    }
    throw HardwareError(ExitCode::write_unconfirmed,
                        "HUNTER readback differs from the request (raw value " +
                            std::to_string(observed) + ")");
}

std::optional<unsigned> read_hunter_fan_preset()
{
    if (!supports_hunter_experiment()) return std::nullopt;
    HonorWmiSession session;
    if (read_value(session, commands(FirmwareSetting::performance).read) != 3) return std::nullopt;
    // WmiTable dispatches 07 0D to GSFV, which reads the same EC field written by IFCI (07 08).
    try {
        const auto response = session.call(0x0D07);
        if (response.size() < 2) return std::nullopt;
        const auto preset = std::find(hunter_fan_presets.begin(), hunter_fan_presets.end(), response[1]);
        if (preset != hunter_fan_presets.end()) {
            return static_cast<unsigned>(preset - hunter_fan_presets.begin() + 1);
        }
    } catch (const FirmwareError&) {
        return std::nullopt;
    }
    return std::nullopt;
}

void write_hunter_fan_preset(unsigned level, bool adapter_confirmed, bool original_200w_confirmed)
{
    if (level < 1 || level > hunter_fan_presets.size()) {
        throw HardwareError(ExitCode::usage, "HUNTER fan preset must be between 1 and 5");
    }
    if (level >= 4 && !original_200w_confirmed) {
        throw HardwareError(ExitCode::usage,
                            "Confirm the original 200 W HONOR adapter with --confirm-original-200w for presets 4 and 5");
    }
    require_adapter_confirmation(adapter_confirmed || original_200w_confirmed);
    require_hunter_model();
    require_hunter_power();

    HonorWmiSession session;
    if (read_value(session, commands(FirmwareSetting::performance).read) != 3) {
        throw HardwareError(ExitCode::unsupported, "Fan presets require the firmware to be in HUNTER mode");
    }
    // The five values are from the official UI trace. Firmware echoes the write.
    const auto preset = hunter_fan_presets[level - 1];
    std::vector<std::uint8_t> reply;
    try {
        reply = session.call(with_value(0x0807, preset));
    } catch (const HardwareError& error) {
        if (error.code != ExitCode::failure) throw;
        throw HardwareError(ExitCode::write_unconfirmed,
                            std::string("Fan preset write could not be confirmed: ") + error.what());
    }
    if (reply.size() < 2 || reply[1] != preset) {
        throw HardwareError(ExitCode::write_unconfirmed, "Firmware response did not acknowledge the requested fan preset");
    }
    std::uint8_t observed;
    try {
        observed = read_value(session, 0x0D07);
    } catch (const HardwareError& error) {
        throw HardwareError(ExitCode::write_unconfirmed,
                            std::string("Fan preset was acknowledged but readback failed: ") + error.what());
    }
    if (observed != preset) {
        throw HardwareError(ExitCode::write_unconfirmed, "Fan preset readback differs from the requested level");
    }
}

unsigned read_backlight_timeout()
{
    if (!is_dra_c233_supported_bios()) {
        throw HardwareError(ExitCode::unsupported, "Backlight timeout readback is verified only for DRA-XX, SKU C233, BIOS 1.14 or newer");
    }
    HonorWmiSession session;
    // WmiTable maps 06 12 to GKBT, which returns KBTL and KBTH after the status byte.
    const auto response = session.call(0x1206);
    if (response.size() < 3) {
        throw HardwareError(ExitCode::failure, "Firmware response is missing the backlight timeout");
    }
    return response[1] | (static_cast<unsigned>(response[2]) << 8);
}

void write_backlight_timeout(unsigned seconds)
{
    HonorWmiSession session;
    session.write(with_value(0x1106, seconds));
}

}
