#include "gui/snapshot.hpp"
#include "cli/audio_commands.hpp"
#include "cli/display_commands.hpp"
#include "cli/touch_commands.hpp"
#include "features/battery.hpp"
#include "features/charger_monitor.hpp"
#include "features/firmware_settings.hpp"
#include "features/sensors.hpp"
#include "hardware/honor_wmi.hpp"

#include <charconv>

namespace honor {

ipc::Reply gui_snapshot(const ipc::Arguments& arguments, const ipc::Dispatch& read_command)
{
    const auto privilege = ipc::elevated() ? "administrator" : "standard";
    if (arguments.size() == 3 && arguments[1] == "display") {
        unsigned index = 0;
        const auto& raw = arguments[2];
        const auto parsed = std::from_chars(raw.data(), raw.data() + raw.size(), index);
        if (parsed.ec == std::errc{} && parsed.ptr == raw.data() + raw.size() && index <= 64) {
            auto fields = display_snapshot(index);
            fields.emplace_back("privilege", privilege);
            return {0, {}, {}, std::move(fields)};
        }
    }
    if (arguments.size() != 2) return {2, {}, "Invalid GUI status request"};

    ipc::Reply reply;
    reply.fields.emplace_back("privilege", privilege);
    const auto collect = [&](const char* section, const auto& query) {
        try { query(); }
        catch (const HardwareError& error) {
            reply.fields.emplace_back(std::string(section) + "_error", error.what());
            if (error.code == ExitCode::access_denied) reply.fields.emplace_back(section, "access_denied");
        }
        catch (const std::exception& error) {
            reply.fields.emplace_back(std::string(section) + "_error", error.what());
        }
    };
    const auto read = [&](const char* field, ipc::Arguments command) {
        const auto state = read_command(command);
        if (state.code != 0) {
            reply.fields.emplace_back(std::string(field) + "_error", state.error);
            return;
        }
        const auto end = state.output.find_first_of("\r\n");
        reply.fields.emplace_back(field, state.output.substr(0, end));
    };
    const auto& page = arguments[1];
    const bool tray_menu = page == "tray-menu";
    const bool tray = tray_menu || page == "tray";
    if (page == "keyboard" || tray_menu) {
        read("backlight", {"backlight", "get"});
        read("backlight_timeout", {"backlight", "timeout-get"});
        read("fn", {"fn-lock", "get"});
        if (!tray_menu) return reply;
    }
    if (page == "touch" || tray_menu) {
        read("screen", {"touchscreen", "get"});
        collect("pad", [&] { check_touchpad(); reply.fields.emplace_back("pad", "available"); });
        if (!tray_menu) return reply;
    }
    if (page == "audio" || tray_menu) {
        read("mic", {"audio", "mic", "get"});
        reply.fields.emplace_back("mic_sync", audio_sync_active() ? "on" : "off");
        read("speaker", {"audio", "speaker", "get"});
        read("pickup", {"audio", "pickup", "get"});
        read("camera", {"camera", "get"});
        if (!tray_menu) return reply;
    }
    if (page != "battery" && page != "performance" && !tray) return {2, {}, "Invalid GUI status request"};
    if (page == "battery" || tray_menu) {
        collect("battery", [&] {
            HonorWmiSession session;
            const auto thresholds = battery::decode(session.call(battery::read_command));
            reply.fields.emplace_back("start", std::to_string(thresholds.start));
            reply.fields.emplace_back("stop", std::to_string(thresholds.stop));
        });
    }
    if (page == "battery") {
        std::optional<bool> on_ac;
        collect("power", [&] {
            const auto power = read_power();
            on_ac = power.on_ac;
            if (power.battery_percent) reply.fields.emplace_back("percent", std::to_string(*power.battery_percent));
            if (power.on_ac) reply.fields.emplace_back("source", *power.on_ac ? "ac" : "battery");
        });
        collect("charger", [&] {
            const auto charger = read_charger_status();
            on_ac = charger.on_ac;
            reply.fields.emplace_back("charger_adapter", charger_adapter_name(charger));
            if (charger.usb_pd_watts) {
                reply.fields.emplace_back("charger_watts", std::to_string(*charger.usb_pd_watts));
            }
        });
        const auto alert = charger_monitor_status(on_ac);
        reply.fields.emplace_back("charger_warning", alert.warning);
        reply.fields.emplace_back("charger_monitor", alert.monitoring);
        return reply;
    }
    reply.fields.emplace_back("hunter_supported", supports_hunter_experiment() ? "yes" : "no");
    const auto add_reading = [&](const char* name, std::optional<int> value) {
        if (value) reply.fields.emplace_back(name, std::to_string(*value));
    };
    collect("fan_power", [&] {
        const auto power = read_power();
        if (tray) {
            add_reading("percent", power.battery_percent);
            if (power.on_ac) reply.fields.emplace_back("source", *power.on_ac ? "ac" : "battery");
        }
        if (power.on_ac == true && power.battery_percent.value_or(0) >= 20) {
            reply.fields.emplace_back("fan_power", "ready");
        }
    });
    if (page == "performance") {
        collect("temperature", [&] {
            const auto readings = read_temperatures();
            add_reading("cpu_c", readings.cpu);
            add_reading("battery_c", readings.battery);
        });
        collect("fan1", [&] {
            const auto readings = read_fan(0);
            add_reading("fan1_actual", readings.actual);
            add_reading("fan1_target", readings.target);
        });
        collect("fan2", [&] {
            const auto readings = read_fan(1);
            add_reading("fan2_actual", readings.actual);
            add_reading("fan2_target", readings.target);
        });
    }
    if (page == "performance" || tray_menu) {
        collect("lid", [&] {
            const auto lid = read_setting(FirmwareSetting::lid_power_on);
            if (lid <= 1) reply.fields.emplace_back("lid", lid ? "on" : "off");
        });
    }
    std::optional<std::uint8_t> mode;
    collect("performance", [&] {
        mode = read_setting(FirmwareSetting::performance);
        if (mode == 0) reply.fields.emplace_back("performance", "smart");
        if (mode == 1) reply.fields.emplace_back("performance", "performance");
        if (mode == 3) reply.fields.emplace_back("performance", "hunter");
    });
    if (mode == 3) {
        collect("fan_preset", [&] {
            if (const auto preset = read_hunter_fan_preset()) {
                reply.fields.emplace_back("fan_preset", std::to_string(*preset));
            }
        });
    }
    if (tray_menu) {
        collect("display", [&] {
            auto fields = display_snapshot(0, false);
            for (auto& item : fields) reply.fields.push_back(std::move(item));
        });
    } else if (tray) {
        read("mic", {"audio", "mic", "get"});
        read("brightness", {"display", "brightness", "get"});
    }
    return reply;
}

}
