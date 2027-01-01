#include "features/sensors.hpp"
#include "hardware/honor_wmi.hpp"
#include "hardware/machine_model.hpp"

#include <windows.h>

#include <algorithm>

namespace honor {
namespace {

// A rejected sensor command can indicate a model without that sensor.
std::vector<std::uint8_t> read_optional(HonorWmiSession& session, std::uint64_t command)
{
    try {
        return session.call(command);
    } catch (const FirmwareError&) {
        return {};
    }
}

std::optional<int> word_at(const std::vector<std::uint8_t>& bytes, std::size_t offset)
{
    if (bytes.size() < offset + 2) return std::nullopt;
    return bytes[offset] | (bytes[offset + 1] << 8);
}

}

Temperatures read_temperatures()
{
    HonorWmiSession session;
    const auto cpu = read_optional(session, 0x00000202);
    const auto battery = read_optional(session, 0x000E0202);
    Temperatures readings;
    if (cpu.size() >= 3 && cpu[2] != 0) readings.cpu = cpu[2];
    if (battery.size() >= 3) readings.battery = battery[2];
    return readings;
}

FanSpeeds read_fan(unsigned index, bool raw)
{
    HonorWmiSession session;
    const auto response = read_optional(session, 0x0802 | (index << 16));
    auto actual = word_at(response, 1);
    if (!raw && actual && *actual > 8000) actual.reset();
    return {actual, word_at(response, 3)};
}

ChargerStatus read_charger_status()
{
    ChargerStatus status;
    status.on_ac = read_power().on_ac;
    if (status.on_ac == false) {
        status.usb_pd = UsbPdStatus::on_battery;
        return status;
    }

    std::int64_t best = 0;
    unsigned ports_without_contract = 0;
    try {
        HonorWmiSession session;
        for (const unsigned port : {0U, 1U}) {
            const auto mv = word_at(read_optional(session, 0x0902 | (port << 16)), 2);
            if (!mv) continue;
            if (*mv == 0) {
                ++ports_without_contract;
                continue;
            }
            const auto ma = word_at(read_optional(session, 0x0902 | ((port | 0x10) << 16)), 2);
            if (!ma) continue;
            const auto microwatts = static_cast<std::int64_t>(*mv) * *ma;
            if (microwatts <= 400'000'000) best = std::max(best, microwatts);
        }
        if (status.on_ac == true && ports_without_contract == 2 && is_dra_c233_supported_bios()) {
            // On this firmware, 06 3C returned 01 on the 200 W barrel supply
            // and 00 both on battery and while USB-C negotiated 135 W.
            const auto response = read_optional(session, 0x3C06);
            status.barrel_detected = response.size() > 1 && response[1] == 1;
        }
    } catch (const HardwareError& error) {
        if (error.code == ExitCode::access_denied) {
            status.usb_pd = UsbPdStatus::access_denied;
            return status;
        }
        if (error.code == ExitCode::unsupported) return status;
        throw;
    }
    const auto watts = (best + 500'000) / 1'000'000;
    if (watts != 0) {
        status.usb_pd = UsbPdStatus::reported;
        status.usb_pd_watts = static_cast<int>(watts);
    } else if (ports_without_contract == 2) {
        status.usb_pd = UsbPdStatus::no_contract;
    }
    return status;
}

unsigned read_charger_adapter_raw()
{
    if (!is_dra_c233_supported_bios()) {
        throw HardwareError(ExitCode::unsupported, "The raw adapter query is available only on DRA-XX, SKU C233, BIOS 1.14 or newer");
    }
    HonorWmiSession session;
    // WmiTable maps 02 0E to GADI. Selector 01 returns a word whose meaning is unverified.
    const auto value = word_at(session.call(0x010E02), 1);
    if (!value) throw HardwareError(ExitCode::failure, "Firmware response is missing the raw adapter value");
    return *value;
}

const char* charger_adapter_name(const ChargerStatus& status)
{
    if (status.barrel_detected) return "barrel";
    if (status.usb_pd == UsbPdStatus::reported) return "usb-c-pd";
    if (status.on_ac == false) return "none";
    return "unknown";
}

PowerStatus read_power()
{
    SYSTEM_POWER_STATUS status{};
    if (!GetSystemPowerStatus(&status)) {
        throw HardwareError(ExitCode::failure, "Could not read Windows power status");
    }
    PowerStatus readings;
    if (status.ACLineStatus <= 1) readings.on_ac = status.ACLineStatus == 1;
    if (status.BatteryLifePercent <= 100) readings.battery_percent = status.BatteryLifePercent;
    return readings;
}

}
