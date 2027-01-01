#include "cli/audio_commands.hpp"
#include "cli/battery_command.hpp"
#include "cli/diagnose_commands.hpp"
#include "cli/display_commands.hpp"
#include "cli/firmware_commands.hpp"
#include "cli/touch_commands.hpp"
#include "features/charger_monitor.hpp"
#include "gui/snapshot.hpp"
#include "hardware/honor_wmi.hpp"
#include "ipc/local_server.hpp"
#include "log.hpp"

#include <CLI/CLI.hpp>
#include <windows.h>

#include <algorithm>
#include <iostream>
#include <sstream>

namespace {

using honor::ipc::Arguments;
using honor::ipc::Reply;
using honor::log::Channel;

int execute(const Arguments& arguments, bool background = false)
{
    CLI::App app{"HONOR MagicBook hardware controls", "honormanager"};
    app.set_version_flag("--version", HONORMANAGER_VERSION);
    app.require_subcommand(1, 1);
    honor::add_battery_command(app);
    honor::add_firmware_commands(app);
    honor::add_display_commands(app, background);
    honor::add_touch_commands(app, background);
    honor::add_audio_commands(app, background);
    honor::add_diagnose_commands(app);

    try {
        std::vector<const char*> argv{"honormanager"};
        for (const auto& argument : arguments) argv.push_back(argument.c_str());
        app.parse(static_cast<int>(argv.size()), argv.data());
    } catch (const CLI::ParseError& error) {
        return app.exit(error) == 0 ? 0 : static_cast<int>(honor::ExitCode::usage);
    } catch (const honor::HardwareError& error) {
        if (!background && error.code != honor::ExitCode::usage) {
            honor::log::write(Channel::cli, "hardware_failed", error.what(), static_cast<long>(error.code));
        }
        std::cerr << "honormanager: " << error.what() << '\n';
        return static_cast<int>(error.code);
    } catch (const std::exception& error) {
        if (!background) honor::log::write(Channel::cli, "command_failed", error.what(), 1);
        std::cerr << "honormanager: " << error.what() << '\n';
        return static_cast<int>(honor::ExitCode::failure);
    }
    return static_cast<int>(honor::ExitCode::success);
}

class StreamCapture {
public:
    StreamCapture(std::ostream& stream, std::streambuf* buffer)
        : stream_(stream), original_(stream.rdbuf(buffer)) {}
    ~StreamCapture() { stream_.rdbuf(original_); }

private:
    std::ostream& stream_;
    std::streambuf* original_;
};

Reply dispatch_cli(const Arguments& arguments)
{
    std::ostringstream output;
    std::ostringstream error;
    StreamCapture capture_out(std::cout, output.rdbuf());
    StreamCapture capture_err(std::cerr, error.rdbuf());
    const auto code = execute(arguments, true);
    return {code, output.str(), error.str()};
}

std::string_view command_group(const Arguments& arguments, std::size_t index = 0)
{
    constexpr std::string_view groups[]{"battery", "performance", "backlight", "fn-lock", "lid-power",
        "sensors", "display", "touchpad", "touchscreen", "camera", "audio", "diagnose", "server"};
    const auto group = index < arguments.size() ? std::string_view(arguments[index]) : std::string_view{};
    if (std::find(std::begin(groups), std::end(groups), group) != std::end(groups)) return group;
    for (const auto& argument : arguments) {
        if (argument == "-h" || argument == "--help") return "help";
        if (argument == "--version") return "version";
    }
    return "unknown_command";
}

Reply dispatch(const Arguments& arguments)
{
    if (!arguments.empty() && arguments.front() == "gui") {
        auto reply = honor::gui_snapshot(arguments, dispatch_cli);
        for (const auto& [key, value] : reply.fields) {
            if (key.ends_with("_error")) honor::log::write(Channel::server, key, value);
        }
        return reply;
    }
    auto reply = dispatch_cli(arguments);
    honor::log::write(Channel::server, command_group(arguments),
                      reply.code == static_cast<int>(honor::ExitCode::usage) ? "" : reply.error, reply.code);
    return reply;
}

int print_reply(const Reply& reply)
{
    std::cout << reply.output;
    std::cerr << reply.error;
    return reply.code;
}

int manage_server(const Arguments& arguments)
{
    const bool upgrade = arguments.size() == 3 && arguments[1] == "upgrade";
    const bool scheduled = arguments == Arguments{"server", "run", "--scheduled"};
    if (scheduled) {
        FreeConsole();
        if (!honor::ipc::elevated()) {
            honor::log::write(Channel::server, "start_failed", "Scheduled backend requires elevation", ERROR_ELEVATION_REQUIRED);
            return ERROR_ELEVATION_REQUIRED;
        }
    }
    if (arguments == Arguments{"server", "run"} || scheduled || upgrade) {
        const auto cleanup = [] {
            honor::stop_charger_monitor();
            honor::stop_touchpad_listener();
            honor::stop_audio_sync();
            honor::release_display_overrides();
        };
        try {
            honor::log::write(Channel::server, "starting", honor::ipc::elevated() ? "administrator" : "standard");
            if (upgrade) honor::ipc::prepare_elevated_server(arguments[2]);
            honor::start_charger_monitor();
            honor::ipc::serve(dispatch, cleanup);
        } catch (const std::exception& error) {
            honor::log::write(Channel::server, "server_failed", error.what(), 1);
            try { cleanup(); } catch (const std::exception& cleanup_error) {
                honor::log::write(Channel::server, "cleanup_failed", cleanup_error.what(), 1);
            }
            throw;
        }
        honor::log::write(Channel::server, "stopped");
        return 0;
    }
    if (arguments == Arguments{"server", "start"}) return print_reply(honor::ipc::start());
    if (arguments == Arguments{"server", "status"} || arguments == Arguments{"server", "stop"}) {
        return print_reply(honor::ipc::request(arguments));
    }
    if (arguments == Arguments{"server", "--help"} || arguments == Arguments{"server", "-h"}) {
        std::cout << "Usage: honormanager server <start|run|status|stop>\n";
        return 0;
    }
    std::cerr << "Usage: honormanager server <start|run|status|stop>\n";
    return static_cast<int>(honor::ExitCode::usage);
}

int run(const Arguments& arguments)
{
    try {
        if (!arguments.empty() && arguments.front() == "server") return manage_server(arguments);
        if (!arguments.empty() && arguments.front() == "--direct") {
            return execute(Arguments(arguments.begin() + 1, arguments.end()));
        }
        const auto local_help = std::any_of(arguments.begin(), arguments.end(), [](const auto& arg) {
            return arg == "-h" || arg == "--help" || arg == "--version";
        });
        if (arguments.empty() || local_help) {
            if (arguments == Arguments{"--help"} || arguments == Arguments{"-h"}) {
                std::cout << "Local server: honormanager server <start|run|status|stop>\n"
                          << "Direct execution: honormanager --direct <command>\n\n";
            }
            return execute(arguments);
        }
        return print_reply(honor::ipc::request(arguments));
    } catch (const std::exception& error) {
        honor::log::write(Channel::cli, "execution_failed", error.what(), 1);
        std::cerr << "honormanager: " << error.what()
                  << '\n';
        return static_cast<int>(honor::ExitCode::failure);
    }
}

}

int main(int argc, char** argv)
{
    const Arguments arguments(argv + 1, argv + argc);
    const auto result = run(arguments);
    const bool direct = !arguments.empty() && arguments[0] == "--direct";
    const bool backend = arguments.size() >= 2 && arguments[0] == "server" &&
                         (arguments[1] == "run" || arguments[1] == "upgrade");
    if (!backend) {
        honor::log::write(Channel::cli, command_group(arguments, direct ? 1 : 0),
                          direct ? "direct" : "cli", result);
    }
    return result;
}
