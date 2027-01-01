#include "cli/touch_commands.hpp"
#include "cli/device_options.hpp"
#include "hardware/honor_wmi.hpp"
#include "log.hpp"

#include <windows.h>
#include <cfgmgr32.h>
#include <cfg.h>
#include <setupapi.h>
extern "C" {
#include <hidsdi.h>
}

#include <array>
#include <atomic>
#include <iostream>
#include <set>
#include <sstream>
#include <thread>

namespace honor {
namespace {

struct FileCloser {
    void operator()(void* value) const { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
using File = std::unique_ptr<void, FileCloser>;

struct Devices {
    HDEVINFO handle;
    ~Devices() { if (handle != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(handle); }
};

[[noreturn]] void device_error(const char* action, DWORD error)
{
    throw HardwareError(error == ERROR_ACCESS_DENIED ? ExitCode::access_denied : ExitCode::failure,
                        std::string(action) + " (Windows error " + std::to_string(error) + ")");
}

constexpr wchar_t registry_path[] = L"SOFTWARE\\HonorManager";
constexpr wchar_t touchscreen_id[] = L"TouchscreenController";

bool disabled(DEVINST device)
{
    ULONG status = 0, problem = 0;
    if (CM_Get_DevNode_Status(&status, &problem, device, 0) != CR_SUCCESS) {
        throw HardwareError(ExitCode::failure, "Could not read the touchscreen controller status");
    }
    return (status & DN_HAS_PROBLEM) != 0 && problem == CM_PROB_DISABLED;
}

std::wstring touchscreen()
{
    constexpr GUID hid_class{0x745a17a0, 0x74d3, 0x11d0, {0xb6, 0xfe, 0x00, 0xa0, 0xc9, 0x0f, 0x57, 0xda}};
    Devices devices{SetupDiGetClassDevsW(&hid_class, nullptr, nullptr, DIGCF_PRESENT)};
    if (devices.handle == INVALID_HANDLE_VALUE) device_error("Enumerate touchscreen", GetLastError());
    std::set<std::wstring> parents;
    for (DWORD i = 0;; ++i) {
        SP_DEVINFO_DATA info{};
        info.cbSize = sizeof(info);
        if (!SetupDiEnumDeviceInfo(devices.handle, i, &info)) break;
        DWORD bytes = 0;
        DWORD type = 0;
        SetupDiGetDeviceRegistryPropertyW(devices.handle, &info, SPDRP_HARDWAREID, &type, nullptr, 0, &bytes);
        if (!bytes) continue;
        std::vector<wchar_t> ids(bytes / sizeof(wchar_t) + 2);
        if (!SetupDiGetDeviceRegistryPropertyW(devices.handle, &info, SPDRP_HARDWAREID, &type,
                                               reinterpret_cast<BYTE*>(ids.data()), bytes, nullptr) ||
            type != REG_MULTI_SZ) continue;
        bool matched = false;
        for (const wchar_t* entry = ids.data(); *entry; entry += std::wcslen(entry) + 1) {
            if (std::wstring_view(entry).find(L"UP:000D_U:0004") != std::wstring::npos) matched = true;
        }
        if (!matched) continue;
        DEVINST parent;
        std::array<wchar_t, MAX_DEVICE_ID_LEN> id{};
        if (CM_Get_Parent(&parent, info.DevInst, 0) == CR_SUCCESS &&
            CM_Get_Device_IDW(parent, id.data(), static_cast<ULONG>(id.size()), 0) == CR_SUCCESS &&
            std::wstring_view(id.data()).starts_with(L"ACPI\\")) parents.insert(id.data());
    }
    if (parents.size() == 1) return *parents.begin();
    if (parents.size() > 1) {
        throw HardwareError(ExitCode::unsupported, "Multiple touchscreen controllers found");
    }
    std::array<wchar_t, MAX_DEVICE_ID_LEN> saved{};
    DWORD bytes = sizeof(saved);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, registry_path, touchscreen_id, RRF_RT_REG_SZ,
                     nullptr, saved.data(), &bytes) == ERROR_SUCCESS &&
        std::wstring_view(saved.data()).starts_with(L"ACPI\\")) {
        DEVINST device;
        if (CM_Locate_DevNodeW(&device, saved.data(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS &&
            disabled(device)) return saved.data();
    }
    throw HardwareError(ExitCode::unsupported, "No supported ACPI touchscreen controller");
}

void touchscreen_control(int wanted)
{
    auto id = touchscreen();
    DEVINST device;
    if (CM_Locate_DevNodeW(&device, id.data(), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
        throw HardwareError(ExitCode::unsupported, "Touchscreen controller disappeared");
    }
    if (wanted >= 0 && disabled(device) == (wanted != 0)) {
        if (wanted == 0) {
            HKEY key = nullptr;
            auto result = RegCreateKeyExW(HKEY_LOCAL_MACHINE, registry_path, 0, nullptr, 0,
                                          KEY_SET_VALUE, nullptr, &key, nullptr);
            if (result != ERROR_SUCCESS) device_error("Store touchscreen recovery ID", result);
            result = RegSetValueExW(key, touchscreen_id, 0, REG_SZ,
                                    reinterpret_cast<const BYTE*>(id.c_str()),
                                    static_cast<DWORD>((id.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(key);
            if (result != ERROR_SUCCESS) device_error("Store touchscreen recovery ID", result);
        }
        const auto result = wanted ? CM_Enable_DevNode(device, 0) : CM_Disable_DevNode(device, CM_DISABLE_PERSIST);
        if (result != CR_SUCCESS) {
            throw HardwareError(result == CR_ACCESS_DENIED ? ExitCode::access_denied : ExitCode::failure,
                                "Touchscreen switch failed (Configuration Manager " + std::to_string(result) + ")");
        }
        if (wanted) CM_Reenumerate_DevNode(device, CM_REENUMERATE_SYNCHRONOUS);
    }
    const auto off = disabled(device);
    if (wanted >= 0 && off == (wanted != 0)) {
        throw HardwareError(ExitCode::write_unconfirmed, "Touchscreen status did not confirm the change");
    }
    std::cout << (off ? "off" : "on") << '\n';
}

File open_touchpad(std::ostream* diagnostics = nullptr)
{
    GUID hid{};
    HidD_GetHidGuid(&hid);
    Devices devices{SetupDiGetClassDevsW(&hid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE)};
    if (devices.handle == INVALID_HANDLE_VALUE) device_error("Enumerate HID interfaces", GetLastError());
    bool found = false;
    for (DWORD i = 0;; ++i) {
        SP_DEVICE_INTERFACE_DATA info{};
        info.cbSize = sizeof(info);
        if (!SetupDiEnumDeviceInterfaces(devices.handle, nullptr, &hid, i, &info)) break;
        DWORD size = 0;
        SetupDiGetDeviceInterfaceDetailW(devices.handle, &info, nullptr, 0, &size, nullptr);
        if (size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;
        std::vector<unsigned char> detail(size);
        auto* path = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detail.data());
        path->cbSize = sizeof(*path);
        if (!SetupDiGetDeviceInterfaceDetailW(devices.handle, &info, path, size, nullptr, nullptr)) continue;
        const auto open = [&](DWORD access) {
            return File(CreateFileW(path->DevicePath, access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
        };
        const auto probe = open(0);
        if (probe.get() == INVALID_HANDLE_VALUE) continue;
        HIDD_ATTRIBUTES attr{};
        attr.Size = sizeof(attr);
        if (!HidD_GetAttributes(probe.get(), &attr)) continue;
        const bool supported_device = (attr.VendorID == 0x27C6 && attr.ProductID == 0x0F9A) ||
                                      (attr.VendorID == 0x35CC && attr.ProductID == 0x0104);
        const bool observed_device = attr.VendorID == 0x347D && attr.ProductID == 0x7853;
        if (!supported_device && !(diagnostics && observed_device)) continue;
        PHIDP_PREPARSED_DATA data = nullptr;
        if (!HidD_GetPreparsedData(probe.get(), &data)) continue;
        HIDP_CAPS caps{};
        const auto status = HidP_GetCaps(data, &caps);
        HidD_FreePreparsedData(data);
        if (status != HIDP_STATUS_SUCCESS) continue;
        const bool vendor_collection = caps.UsagePage == 0xFF00 && caps.Usage == 1;
        const bool supported = supported_device && vendor_collection &&
                               caps.InputReportByteLength == 9 && caps.OutputReportByteLength == 9;
        if (diagnostics) {
            std::ostringstream line;
            line << std::hex << "vid=" << attr.VendorID << " pid=" << attr.ProductID
                 << " usage_page=" << caps.UsagePage << " usage=" << caps.Usage << std::dec
                 << " input_bytes=" << caps.InputReportByteLength
                 << " output_bytes=" << caps.OutputReportByteLength
                 << " feature_bytes=" << caps.FeatureReportByteLength
                 << " honor_manager_controls=" << (supported ? "supported" : "unsupported");
            *diagnostics << line.str() << '\n';
            found = true;
            continue;
        }
        if (!supported) continue;
        auto handle = open(GENERIC_READ | GENERIC_WRITE);
        if (handle.get() == INVALID_HANDLE_VALUE) device_error("Open HONOR touchpad", GetLastError());
        return handle;
    }
    if (found) return {};
    throw HardwareError(ExitCode::unsupported, "No compatible HONOR touchpad HID collection");
}

void touchpad_write(HANDLE handle, BYTE command, BYTE value)
{
    std::array<BYTE, 9> report{0x0E, command, value};
    File event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) device_error("Create HID event", GetLastError());
    OVERLAPPED io{};
    io.hEvent = event.get();
    DWORD written = 0;
    if (!WriteFile(handle, report.data(), static_cast<DWORD>(report.size()), &written, &io)) {
        if (GetLastError() != ERROR_IO_PENDING) device_error("Write touchpad report", GetLastError());
        if (WaitForSingleObject(event.get(), 3000) != WAIT_OBJECT_0) {
            CancelIoEx(handle, &io);
            GetOverlappedResult(handle, &io, &written, TRUE);
            throw HardwareError(ExitCode::write_unconfirmed, "Touchpad report timed out");
        }
        if (!GetOverlappedResult(handle, &io, &written, FALSE)) device_error("Write touchpad report", GetLastError());
    }
    if (written != report.size()) throw HardwareError(ExitCode::write_unconfirmed, "Incomplete touchpad report");
}

std::atomic<unsigned> actions{0};
std::atomic<bool> reader_running{false};
std::jthread reader;

void open_quick_settings()
{
    std::array<INPUT, 4> keys{};
    for (auto& key : keys) key.type = INPUT_KEYBOARD;
    keys[0].ki.wVk = keys[3].ki.wVk = VK_LWIN;
    keys[1].ki.wVk = keys[2].ki.wVk = 'A';
    keys[2].ki.dwFlags = keys[3].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(static_cast<UINT>(keys.size()), keys.data(), sizeof(INPUT));
}

void gesture_action(BYTE type, BYTE value)
{
    const auto active = actions.load();
    if ((active & 1) && type == 0x03 && (value == 1 || value == 2)) {
        const auto current = static_cast<int>(monitor_brightness());
        monitor_brightness(std::clamp(current + (value == 1 ? 3 : -3), 0, 100));
    } else if ((active & 2) && type == 0x0A && value == 3) {
        open_quick_settings();
    } else if ((active & 4) && (type == 0x08 || type == 0x09) && value == 0) {
        const auto foreground = GetForegroundWindow();
        if (!foreground || foreground == GetShellWindow() || foreground == GetDesktopWindow()) return;
        if (type == 0x08) ShowWindowAsync(foreground, SW_MINIMIZE);
        else PostMessageW(foreground, WM_SYSCOMMAND, SC_CLOSE, 0);
    }
}

void listen(std::stop_token stop, File handle)
{
    File event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    File stop_event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (event && stop_event) {
        std::stop_callback cancel(stop, [&] { SetEvent(stop_event.get()); });
        const HANDLE events[] = {stop_event.get(), event.get()};
        ULONGLONG last_at = 0;
        BYTE last_type = 0, last_value = 0;
        while (!stop.stop_requested()) {
            ResetEvent(event.get());
            OVERLAPPED io{};
            io.hEvent = event.get();
            std::array<BYTE, 9> report{};
            DWORD count = 0;
            if (!ReadFile(handle.get(), report.data(), static_cast<DWORD>(report.size()), &count, &io)) {
                if (GetLastError() != ERROR_IO_PENDING) break;
                if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) {
                    CancelIoEx(handle.get(), &io);
                    GetOverlappedResult(handle.get(), &io, &count, TRUE);
                    break;
                }
                if (!GetOverlappedResult(handle.get(), &io, &count, FALSE)) break;
            }
            if (count < 3 || report[0] != 0x0E) continue;
            const auto now = GetTickCount64();
            const auto min_gap = report[1] == 0x03 ? 35 : 400;
            if (report[1] == last_type && report[2] == last_value &&
                now - last_at < static_cast<ULONGLONG>(min_gap)) continue;
            last_at = now;
            last_type = report[1];
            last_value = report[2];
            try {
                gesture_action(report[1], report[2]);
            } catch (const std::exception& error) {
                log::write(log::Channel::server, "touchpad_gesture_failed", error.what(), 1);
            } catch (...) {
                log::write(log::Channel::server, "touchpad_gesture_failed", "unknown error", 1);
            }
        }
    }
    reader_running = false;
}

void set_gesture(BYTE command, unsigned action, bool enabled, bool background)
{
    if (enabled && action && !background) {
        throw HardwareError(ExitCode::usage, "This gesture requires a running server");
    }
    auto handle = open_touchpad();
    touchpad_write(handle.get(), command, enabled ? 1 : 0);
    if (enabled) actions.fetch_or(action);
    else actions.fetch_and(~action);
    if (actions && !reader_running && background) {
        reader_running = true;
        try {
            reader = std::jthread(listen, std::move(handle));
        } catch (...) {
            reader_running = false;
            throw;
        }
    }
    if (!actions) stop_touchpad_listener();
    std::cout << (enabled ? "on" : "off") << " (HID report written)\n";
}

}

void stop_touchpad_listener() noexcept
{
    actions = 0;
    if (reader.joinable()) {
        reader.request_stop();
        reader.join();
    }
}

void check_touchpad()
{
    open_touchpad();
}

std::string touchpad_diagnostics()
{
    std::ostringstream output;
    open_touchpad(&output);
    const auto raw = output.str();
    std::string joined;
    for (const auto character : raw) {
        if (character == '\n') joined += "; ";
        else if (character != '\r') joined += character;
    }
    while (joined.ends_with("; ")) joined.erase(joined.size() - 2);
    return joined;
}

void add_touch_commands(CLI::App& app, bool background)
{
    auto* screen = app.add_subcommand("touchscreen", "Manage the ACPI touchscreen controller");
    screen->require_subcommand(1, 1);
    screen->add_subcommand("get")->callback([] { touchscreen_control(-1); });
    choice_command(*screen, "set", "Enable or disable the touchscreen", {"on", "off"},
                   [](const auto& value) { touchscreen_control(value == "on"); });

    auto* pad = app.add_subcommand("touchpad", "Manage supported HONOR touchpads");
    pad->require_subcommand(1, 1);
    pad->add_subcommand("diagnostics", "List touchpad HID collection capabilities without sending reports")
        ->callback([] { open_touchpad(&std::cout); });
    choice_command(*pad, "haptics", "Set vibration strength", {"low", "medium", "high"}, [](const auto& value) {
        auto handle = open_touchpad();
        touchpad_write(handle.get(), 0x02, value == "low" ? 0 : value == "medium" ? 1 : 2);
        std::cout << value << " (HID report written)\n";
    });
    choice_command(*pad, "pressure", "Set press sensitivity", {"low", "high"}, [](const auto& value) {
        auto handle = open_touchpad();
        touchpad_write(handle.get(), 0x01, value == "high" ? 1 : 0);
        std::cout << value << " (HID report written)\n";
    });
    auto* gestures = pad->add_subcommand("gesture", "Configure edge and corner actions");
    gestures->require_subcommand(1, 1);
    choice_command(*gestures, "brightness", "Adjust brightness at the left edge", {"on", "off"},
                   [background](const auto& value) { set_gesture(0x07, 1, value == "on", background); });
    choice_command(*gestures, "volume", "Adjust volume at the right edge", {"on", "off"},
                   [background](const auto& value) { set_gesture(0x08, 0, value == "on", background); });
    choice_command(*gestures, "quick-settings", "Open Windows Quick Settings with the two-finger edge gesture",
                   {"on", "off"}, [background](const auto& value) { set_gesture(0x09, 2, value == "on", background); });
    choice_command(*gestures, "corners", "Minimize or close the foreground window from the top corners",
                   {"on", "off"}, [background](const auto& value) { set_gesture(0x0A, 4, value == "on", background); });
}

}
