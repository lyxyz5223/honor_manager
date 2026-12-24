#include "cli/battery_command.hpp"
#include "features/battery.hpp"
#include "hardware/honor_wmi.hpp"

#include <CLI/CLI.hpp>
#include <chrono>
#include <iostream>
#include <memory>
#include <thread>

namespace honor {
namespace {

void print_thresholds(battery::Thresholds thresholds)
{
    std::cout << "start=" << thresholds.start << "% stop=" << thresholds.stop << "%\n";
}

void apply_thresholds(battery::Thresholds thresholds, bool disable = false)
{
    if (!battery::valid(thresholds)) {
        throw HardwareError(ExitCode::usage, "Expected 0 <= start < stop <= 100");
    }
    HonorWmiSession session;
    const auto command = battery::write_command(thresholds);
    if (disable) {
        // The firmware expects the temporary 0,0 pair before the final 0,100 pair.
        try {
            session.write(0x00001003);
        } catch (const HardwareError& error) {
            if (error.code != ExitCode::write_unconfirmed) throw;
            // The temporary pair may already have reached the firmware.
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
        try {
            session.write(command);
        } catch (const HardwareError&) {
            try {
                session.write(command);
            } catch (const HardwareError& error) {
                throw HardwareError(ExitCode::write_unconfirmed,
                                    std::string("Charge limits may still be at 0,0. ") + error.what());
            }
        }
    } else {
        session.write(command);
    }

    battery::Thresholds observed{};
    try {
        observed = battery::decode(session.call(battery::read_command));
    } catch (const std::runtime_error& error) {
        throw HardwareError(ExitCode::write_unconfirmed,
                            std::string("Firmware accepted the write, but readback failed: ") + error.what());
    }
    if (observed != thresholds) {
        throw HardwareError(ExitCode::write_unconfirmed,
                            "Firmware readback differs from the requested range: start=" +
                            std::to_string(observed.start) + "% stop=" +
                            std::to_string(observed.stop) + '%');
    }
    print_thresholds(observed);
}

}

void add_battery_command(CLI::App& app)
{
    auto* battery_cli = app.add_subcommand("battery", "Manage battery charge thresholds");
    battery_cli->require_subcommand(1, 1);
    battery_cli->add_subcommand("get", "Read charge thresholds")->callback([] {
        HonorWmiSession session;
        print_thresholds(battery::decode(session.call(battery::read_command)));
    });

    auto thresholds = std::make_shared<battery::Thresholds>();
    auto* set = battery_cli->add_subcommand("set", "Write and verify charge thresholds");
    set->add_option("--start", thresholds->start, "Start charging below this percentage")->required();
    set->add_option("--stop", thresholds->stop, "Stop charging at this percentage")->required();
    set->callback([thresholds] { apply_thresholds(*thresholds); });

    auto preset_name = std::make_shared<std::string>();
    auto* preset = battery_cli->add_subcommand("preset", "Apply a named charging range");
    preset->add_option("name", *preset_name)->required()
        ->check(CLI::IsMember({"home", "office", "travel"}));
    preset->callback([preset_name] {
        if (*preset_name == "home") apply_thresholds({40, 70});
        else if (*preset_name == "office") apply_thresholds({70, 90});
        else apply_thresholds({95, 100});
    });
    battery_cli->add_subcommand("disable", "Disable charge limits and verify 0-100%")
        ->callback([] { apply_thresholds({0, 100}, true); });
}

}
