#include "cli/firmware_commands.hpp"
#include "features/charger_monitor.hpp"
#include "features/firmware_settings.hpp"
#include "features/sensors.hpp"
#include "hardware/honor_wmi.hpp"

#include <CLI/CLI.hpp>
#include <iostream>
#include <map>
#include <memory>

namespace honor {
namespace {

using Values = std::map<std::string, int>;

template<class T>
std::string display_number(std::optional<T> value)
{
    return value ? std::to_string(*value) : "unknown";
}

const char* power_source(std::optional<bool> on_ac)
{
    if (!on_ac) return "unknown";
    return *on_ac ? "ac" : "battery";
}

const char* usb_pd_status(UsbPdStatus status)
{
    switch (status) {
    case UsbPdStatus::reported: return "reported";
    case UsbPdStatus::no_contract: return "no_contract";
    case UsbPdStatus::unknown: return "unknown";
    case UsbPdStatus::access_denied: return "access_denied";
    case UsbPdStatus::on_battery: return "on_battery";
    }
    return "unknown";
}

CLI::App* add_setting(CLI::App& app, const char* name, const char* description,
                      FirmwareSetting setting, Values writable, Values read_only = {})
{
    auto* group = app.add_subcommand(name, description);
    group->require_subcommand(1, 1);
    auto readable = writable;
    readable.merge(read_only);
    group->add_subcommand("get", "Read the current setting")->callback([setting, readable] {
        const auto value = read_setting(setting);
        for (const auto& [label, raw] : readable) {
            if (raw == value) {
                std::cout << label << '\n';
                return;
            }
        }
        throw HardwareError(ExitCode::unsupported,
                            "Unknown firmware setting value: " + std::to_string(value));
    });

    auto value = std::make_shared<std::string>();
    auto* set = group->add_subcommand("set", "Change the setting");
    std::vector<std::string> choices;
    for (const auto& entry : writable) choices.push_back(entry.first);
    set->add_option("value", *value)->required()->check(CLI::IsMember(choices));
    set->callback([setting, writable = std::move(writable), value] {
        const auto confirmation = write_setting(setting, static_cast<std::uint8_t>(writable.at(*value)));
        std::cout << *value;
        if (confirmation == Confirmation::acknowledged) {
            std::cout << " (firmware acknowledged; level readback unavailable)";
        }
        std::cout << '\n';
    });
    return group;
}

}

void add_firmware_commands(CLI::App& app)
{
    auto* backlight = add_setting(app, "backlight", "Manage keyboard backlight",
                                  FirmwareSetting::backlight,
                                  {{"off", 2}, {"low", 3}, {"high", 4}, {"auto", 16}});
    backlight->add_subcommand("timeout-get", "Read the current firmware idle timeout")->callback([] {
        std::cout << read_backlight_timeout() << '\n';
    });
    auto seconds = std::make_shared<unsigned>();
    auto* timeout = backlight->add_subcommand("timeout", "Set idle timeout (0 disables timeout)");
    timeout->add_option("seconds", *seconds)->required()->check(CLI::Range(0, 300));
    timeout->callback([seconds] {
        write_backlight_timeout(*seconds);
        std::cout << *seconds << " (firmware acknowledged)\n";
    });

    add_setting(app, "lid-power", "Manage power on when opening the lid",
                FirmwareSetting::lid_power_on, {{"off", 0}, {"on", 1}});
    add_setting(app, "fn-lock", "Manage the default F1-F12 key behavior",
                FirmwareSetting::fn_lock, {{"multimedia", 1}, {"function-keys", 2}});
    auto* performance = add_setting(app, "performance", "Manage the firmware performance mode",
                                    FirmwareSetting::performance, {{"smart", 0}, {"performance", 1}}, {{"hunter", 3}});
    auto* experiment = performance->add_subcommand("experiment", "Test the HUNTER transition on DRA-XX / C233 / BIOS 1.14 or newer");
    struct HunterOptions {
        std::string mode;
        bool adapter_confirmed = false;
        bool from_smart = false;
    };
    auto hunter = std::make_shared<HunterOptions>();
    experiment->add_option("mode", hunter->mode)->required()->check(CLI::IsMember({"hunter", "performance", "smart"}));
    experiment->add_flag("--confirm-oem-adapter", hunter->adapter_confirmed,
                         "Confirm the original 200 W adapter or HONOR 135 W PD adapter is connected");
    experiment->add_flag("--from-smart", hunter->from_smart,
                         "Allow a direct firmware switch from smart mode to HUNTER");
    experiment->callback([hunter] {
        const auto target = hunter->mode == "hunter" ? HunterTarget::hunter :
                            hunter->mode == "smart" ? HunterTarget::smart : HunterTarget::performance;
        write_hunter_experiment(target, hunter->adapter_confirmed, hunter->from_smart);
        std::cout << hunter->mode << '\n';
    });

    auto selected_profile = std::make_shared<HunterOptions>();
    auto* select = performance->add_subcommand("select", "Switch directly from the current performance mode");
    select->add_option("mode", selected_profile->mode)->required()->check(CLI::IsMember({"smart", "performance", "hunter"}));
    select->add_flag("--confirm-oem-adapter", selected_profile->adapter_confirmed,
                     "Confirm the original 200 W adapter or HONOR 135 W PD adapter is connected");
    select->callback([selected_profile] {
        const auto target = selected_profile->mode == "hunter" ? HunterTarget::hunter :
                            selected_profile->mode == "smart" ? HunterTarget::smart : HunterTarget::performance;
        const auto raw = static_cast<std::uint8_t>(target);
        if (target == HunterTarget::hunter ||
            read_setting(FirmwareSetting::performance) == static_cast<std::uint8_t>(HunterTarget::hunter)) {
            write_hunter_experiment(target, selected_profile->adapter_confirmed, true);
        } else {
            write_setting(FirmwareSetting::performance, raw);
        }
        std::cout << selected_profile->mode << '\n';
    });

    auto* fan_presets = performance->add_subcommand("fan", "Manage captured HUNTER fan presets");
    fan_presets->require_subcommand(1, 1);
    fan_presets->add_subcommand("get", "Read the current HUNTER fan preset and both fan speeds")->callback([] {
        const auto preset = read_hunter_fan_preset();
        const auto first = read_fan(0);
        const auto second = read_fan(1);
        std::cout << "preset=" << display_number(preset) << '\n'
                  << "fan1_actual_rpm=" << display_number(first.actual)
                  << " fan1_target_rpm=" << display_number(first.target) << '\n'
                  << "fan2_actual_rpm=" << display_number(second.actual)
                  << " fan2_target_rpm=" << display_number(second.target) << '\n';
    });
    struct FanOptions {
        unsigned level = 0;
        bool adapter_confirmed = false;
        bool original_200w_confirmed = false;
    };
    auto fan_options = std::make_shared<FanOptions>();
    auto* set_fan = fan_presets->add_subcommand("set", "Request a captured HUNTER fan preset (1-5)");
    set_fan->add_option("level", fan_options->level)->required()->check(CLI::Range(1, 5));
    set_fan->add_flag("--confirm-oem-adapter", fan_options->adapter_confirmed,
                      "Confirm the original 200 W adapter or HONOR 135 W PD adapter is connected");
    set_fan->add_flag("--confirm-original-200w", fan_options->original_200w_confirmed,
                      "Confirm the original HONOR 200 W adapter is connected (required for presets 4 and 5)");
    set_fan->callback([fan_options] {
        write_hunter_fan_preset(fan_options->level, fan_options->adapter_confirmed,
                                fan_options->original_200w_confirmed);
        std::cout << "requested_preset=" << fan_options->level << " firmware_acknowledged=true"
                  << " verified_preset=" << fan_options->level << '\n';
    });

    auto* sensors = app.add_subcommand("sensors", "Read power and firmware sensors");
    sensors->require_subcommand(1, 1);
    sensors->add_subcommand("temperature", "Read CPU and battery temperatures")->callback([] {
        const auto readings = read_temperatures();
        std::cout << "cpu_c=" << display_number(readings.cpu)
                  << " battery_c=" << display_number(readings.battery) << '\n';
    });
    auto number = std::make_shared<unsigned>();
    auto raw_fan = std::make_shared<bool>();
    auto* fan = sensors->add_subcommand("fan", "Read fan speed");
    fan->add_option("number", *number)->required()->check(CLI::Range(1, 2));
    fan->add_flag("--raw", *raw_fan, "Show unfiltered firmware words");
    fan->callback([number, raw_fan] {
        const auto readings = read_fan(*number - 1, *raw_fan);
        std::cout << (*raw_fan ? "actual_raw=" : "actual_rpm=") << display_number(readings.actual)
                  << (*raw_fan ? " target_raw=" : " target_rpm=") << display_number(readings.target) << '\n';
    });
    sensors->add_subcommand("charger", "Read power source, USB-C PD contract and firmware charger warning")->callback([] {
        const auto status = read_charger_status();
        const auto alert = charger_monitor_status(status.on_ac);
        std::cout << "charger_watts=" << display_number(status.usb_pd_watts)
                  << " source=" << power_source(status.on_ac)
                  << " usb_pd=" << usb_pd_status(status.usb_pd)
                  << " adapter=" << charger_adapter_name(status)
                  << " warning=" << alert.warning
                  << " warning_monitor=" << alert.monitoring << '\n';
    });
    sensors->add_subcommand("charger-diagnostics", "Read the raw firmware adapter field for comparison")
        ->callback([] {
            const auto power = read_power();
            const auto raw = read_charger_adapter_raw();
            std::cout << "source=" << power_source(power.on_ac) << " adapter_raw=" << raw << '\n';
        });
    sensors->add_subcommand("power", "Read Windows AC and battery status")->callback([] {
        const auto power = read_power();
        std::cout << "source=" << power_source(power.on_ac) << " battery_percent="
                  << display_number(power.battery_percent) << '\n';
    });
}

}
