#include "features/charger_monitor.hpp"
#include "log.hpp"
#include "features/sensors.hpp"
#include "hardware/honor_wmi.hpp"

#include <windows.h>

#include <cstring>
#include <mutex>
#include <thread>

namespace honor {
namespace {

enum class Monitor { inactive, starting, listening, unavailable, access_denied };
enum class Warning { none, weak_or_nonstandard, usb_power_error, thunderbolt_power_error };

constexpr GUID power_source_guid{0x5d3e9a59, 0xe9d5, 0x4b00,
                                 {0xa6, 0xbd, 0xff, 0x34, 0xff, 0x51, 0x65, 0x48}};
constexpr wchar_t window_class[] = L"HonorManagerChargerMonitor";

struct State {
    Monitor monitor = Monitor::inactive;
    Warning warning = Warning::none;
    Warning pending = Warning::none;
    ULONGLONG pending_at = 0;
    bool on_ac = false;
};

std::mutex state_mutex;
State state;
std::jthread worker;

void receive_event(std::uint16_t code)
{
    Warning value;
    switch (code) {
    case 0x296: value = Warning::weak_or_nonstandard; break;
    case 0x293: value = Warning::usb_power_error; break;
    case 0x2C2: value = Warning::thunderbolt_power_error; break;
    default: return;
    }
    log::write(log::Channel::server, "charger_firmware_event", {}, code);
    std::lock_guard lock(state_mutex);
    if (state.monitor != Monitor::listening && state.monitor != Monitor::starting) return;
    if (state.on_ac) {
        state.warning = value;
    } else {
        // Firmware can report a failed negotiation before Windows reports AC.
        state.pending = value;
        state.pending_at = GetTickCount64();
    }
}

void set_power_source(bool on_ac)
{
    std::lock_guard lock(state_mutex);
    if (on_ac == state.on_ac) return;
    state.on_ac = on_ac;
    state.warning = on_ac && state.pending != Warning::none &&
                    GetTickCount64() - state.pending_at <= 5000 ? state.pending : Warning::none;
    state.pending = Warning::none;
}

LRESULT CALLBACK power_window(HWND window, UINT message, WPARAM action, LPARAM data)
{
    if (message == WM_POWERBROADCAST && action == PBT_POWERSETTINGCHANGE && data) {
        const auto& setting = *reinterpret_cast<const POWERBROADCAST_SETTING*>(data);
        if (setting.PowerSetting == power_source_guid && setting.DataLength == sizeof(DWORD)) {
            DWORD source = 0;
            std::memcpy(&source, setting.Data, sizeof(source));
            set_power_source(source == 0); // PoAc
        }
        return TRUE;
    }
    return DefWindowProcW(window, message, action, data);
}

void set_monitor(Monitor value)
{
    std::lock_guard lock(state_mutex);
    state.monitor = value;
}

void watch_charger(std::stop_token stop)
{
    try {
        const auto current = read_power();
        set_power_source(current.on_ac == true);
        const auto module = GetModuleHandleW(nullptr);
        WNDCLASSW klass{};
        klass.hInstance = module;
        klass.lpfnWndProc = power_window;
        klass.lpszClassName = window_class;
        if (!RegisterClassW(&klass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            throw std::runtime_error("Could not register the charger monitor window");
        }
        struct Resources {
            HWND window = nullptr;
            HPOWERNOTIFY power = nullptr;
            HANDLE stop_signal = nullptr;
            ~Resources()
            {
                if (power) UnregisterPowerSettingNotification(power);
                if (window) DestroyWindow(window);
                if (stop_signal) CloseHandle(stop_signal);
            }
        } resources;
        resources.window = CreateWindowExW(0, window_class, L"", 0, 0, 0, 0, 0,
                                           HWND_MESSAGE, nullptr, module, nullptr);
        if (!resources.window) throw std::runtime_error("Could not open the charger monitor window");
        resources.power = RegisterPowerSettingNotification(resources.window, &power_source_guid,
                                                           DEVICE_NOTIFY_WINDOW_HANDLE);
        resources.stop_signal = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!resources.power || !resources.stop_signal) {
            throw std::runtime_error("Could not register charger power notifications");
        }
        const std::stop_callback wake(stop, [&] { SetEvent(resources.stop_signal); });
        if (stop.stop_requested()) return;
        HonorWmiEvents events(receive_event, [] {
            set_monitor(Monitor::unavailable);
            log::write(log::Channel::server, "charger_monitor_disconnected");
        });
        {
            std::lock_guard lock(state_mutex);
            if (state.monitor == Monitor::starting) state.monitor = Monitor::listening;
        }
        while (!stop.stop_requested()) {
            const auto result = MsgWaitForMultipleObjects(1, &resources.stop_signal, FALSE, INFINITE, QS_ALLINPUT);
            if (result != WAIT_OBJECT_0 + 1) break;
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                DispatchMessageW(&message);
            }
        }
    } catch (const HardwareError& error) {
        log::write(log::Channel::server, "charger_monitor_failed", error.what(), static_cast<long>(error.code));
        set_monitor(error.code == ExitCode::access_denied ? Monitor::access_denied : Monitor::unavailable);
    } catch (const std::exception& error) {
        log::write(log::Channel::server, "charger_monitor_failed", error.what(), 1);
        set_monitor(Monitor::unavailable);
    }
}

const char* monitor_name(Monitor value)
{
    switch (value) {
    case Monitor::inactive: return "inactive";
    case Monitor::starting: return "starting";
    case Monitor::listening: return "listening";
    case Monitor::unavailable: return "unavailable";
    case Monitor::access_denied: return "access_denied";
    }
    return "unavailable";
}

const char* warning_name(Warning value)
{
    switch (value) {
    case Warning::none: return "none_observed";
    case Warning::weak_or_nonstandard: return "weak_or_nonstandard";
    case Warning::usb_power_error: return "usb_power_error";
    case Warning::thunderbolt_power_error: return "thunderbolt_power_error";
    }
    return "unknown";
}

}

void start_charger_monitor()
{
    set_monitor(Monitor::starting);
    try {
        worker = std::jthread(watch_charger);
    } catch (const std::exception&) {
        set_monitor(Monitor::unavailable);
    }
}

void stop_charger_monitor()
{
    if (worker.joinable()) {
        worker.request_stop();
        worker.join();
    }
    std::lock_guard lock(state_mutex);
    state = {};
}

ChargerMonitorStatus charger_monitor_status(std::optional<bool> on_ac)
{
    std::lock_guard lock(state_mutex);
    if (on_ac == false) return {monitor_name(state.monitor), "on_battery"};
    if (state.warning != Warning::none) return {monitor_name(state.monitor), warning_name(state.warning)};
    return {monitor_name(state.monitor), state.monitor == Monitor::listening ? "none_observed" : "unknown"};
}

}
