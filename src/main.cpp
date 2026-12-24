#include "cli/audio_commands.hpp"
#include "cli/battery_command.hpp"
#include "cli/display_commands.hpp"
#include "cli/firmware_commands.hpp"
#include "cli/touch_commands.hpp"
#include "features/charger_monitor.hpp"
#include "gui/snapshot.hpp"
#include "hardware/honor_wmi.hpp"
#include "ipc/local_server.hpp"

#include <CLI/CLI.hpp>
#include <windows.h>

#include <algorithm>
#include <iostream>
#include <sstream>

namespace {

using honor::ipc::Arguments;
using honor::ipc::Reply;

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

    try {
        std::vector<const char*> argv{"honormanager"};
        for (const auto& argument : arguments) argv.push_back(argument.c_str());
        app.parse(static_cast<int>(argv.size()), argv.data());
    } catch (const CLI::ParseError& error) {
        return app.exit(error) == 0 ? 0 : static_cast<int>(honor::ExitCode::usage);
    } catch (const honor::HardwareError& error) {
        std::cerr << "honormanager: " << error.what() << '\n';
        return static_cast<int>(error.code);
    } catch (const std::exception& error) {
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

Reply dispatch(const Arguments& arguments)
{
    if (!arguments.empty() && arguments.front() == "gui") return honor::gui_snapshot(arguments, dispatch_cli);
    return dispatch_cli(arguments);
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
        if (!honor::ipc::elevated()) return ERROR_ELEVATION_REQUIRED;
    }
    if (arguments == Arguments{"server", "run"} || scheduled || upgrade) {
        if (upgrade) honor::ipc::prepare_elevated_server(arguments[2]);
        honor::start_charger_monitor();
        const auto cleanup = [] {
            honor::stop_charger_monitor();
            honor::stop_touchpad_listener();
            honor::stop_audio_sync();
            honor::release_display_overrides();
        };
        try {
            honor::ipc::serve(dispatch, cleanup);
        } catch (...) {
            try { cleanup(); } catch (const std::exception&) {}
            throw;
        }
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

}

int main(int argc, char** argv)
{
    const Arguments arguments(argv + 1, argv + argc);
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
        std::cerr << "honormanager: " << error.what()
                  << '\n';
        return static_cast<int>(honor::ExitCode::failure);
    }
}
