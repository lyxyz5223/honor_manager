#include "cli/diagnose_commands.hpp"
#include "cli/touch_commands.hpp"
#include "hardware/honor_wmi.hpp"
#include "hardware/machine_model.hpp"
#include "ipc/local_server.hpp"

#include <CLI/CLI.hpp>
#include <windows.h>

#include <iostream>
#include <string>
#include <string_view>

namespace honor {
namespace {

std::string utf8(std::wstring_view text)
{
    if (text.empty()) return {};
    const auto width = static_cast<int>(text.size());
    const auto size = WideCharToMultiByte(CP_UTF8, 0, text.data(), width, nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), width, result.data(), size, nullptr, nullptr);
    return result;
}

}

void add_diagnose_commands(CLI::App& app)
{
    auto* diagnose = app.add_subcommand("diagnose", "Show machine, privilege and capability diagnostics");
    diagnose->callback([] {
        const auto identity = machine_identity();
        std::cout << "version=" << HONORMANAGER_VERSION << '\n'
                  << "product=" << utf8(identity.product) << '\n'
                  << "sku=" << utf8(identity.sku) << '\n'
                  << "bios=" << utf8(identity.bios) << '\n'
                  << "firmware_supported=" << (is_dra_c233_supported_bios() ? "yes" : "no") << '\n'
                  << "privilege=" << (ipc::elevated() ? "administrator" : "standard") << '\n';
        try {
            const auto touchpad = touchpad_diagnostics();
            std::cout << "touchpad=" << (touchpad.empty() ? "none" : touchpad) << '\n';
        } catch (const HardwareError& error) {
            std::cout << "touchpad_error=" << error.what() << '\n';
        } catch (const std::exception& error) {
            std::cout << "touchpad_error=" << error.what() << '\n';
        }
    });
}

}
