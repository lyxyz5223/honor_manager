#pragma once

#include <optional>

namespace honor {

struct Temperatures {
    std::optional<int> cpu;
    std::optional<int> battery;
};

struct FanSpeeds {
    std::optional<int> actual;
    std::optional<int> target;
};

struct PowerStatus {
    std::optional<bool> on_ac;
    std::optional<unsigned> battery_percent;
};

enum class UsbPdStatus { reported, no_contract, unknown, access_denied, on_battery };

struct ChargerStatus {
    std::optional<bool> on_ac;
    UsbPdStatus usb_pd = UsbPdStatus::unknown;
    std::optional<int> usb_pd_watts;
    bool barrel_detected = false;
};

Temperatures read_temperatures();
FanSpeeds read_fan(unsigned index, bool raw = false);
PowerStatus read_power();
ChargerStatus read_charger_status();
unsigned read_charger_adapter_raw();
const char* charger_adapter_name(const ChargerStatus& status);

}
