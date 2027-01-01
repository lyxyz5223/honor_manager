#include "cli/display_commands.hpp"
#include "cli/device_options.hpp"
#include "hardware/color_lut.hpp"
#include "hardware/honor_wmi.hpp"

#include <windows.h>
#include <physicalmonitorenumerationapi.h>
#include <highlevelmonitorconfigurationapi.h>
#include <icm.h>

#include <array>
#include <bit>
#include <cmath>
#include <cwchar>
#include <iostream>
#include <map>
#include <set>
#include <utility>

namespace honor {
namespace {

struct Display {
    DISPLAYCONFIG_PATH_INFO path;
    std::wstring name;
    bool internal;
};

std::vector<Display> displays()
{
    for (int attempt = 0; attempt < 3; ++attempt) {
        UINT32 count = 0, modes_count = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &count, &modes_count) != ERROR_SUCCESS) break;
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(count);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modes_count);
        const auto status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &count, paths.data(),
                                               &modes_count, modes.data(), nullptr);
        if (status == ERROR_INSUFFICIENT_BUFFER) continue;
        if (status != ERROR_SUCCESS) break;
        std::vector<Display> result;
        for (UINT32 i = 0; i < count; ++i) {
            const auto& path = paths[i];
            if (!path.targetInfo.targetAvailable) continue;
            DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
            source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source),
                             path.sourceInfo.adapterId, path.sourceInfo.id};
            if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) continue;
            const auto tech = path.targetInfo.outputTechnology;
            const bool internal = tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL ||
                tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED ||
                tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED ||
                tech == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS;
            result.push_back({path, source.viewGdiDeviceName, internal});
        }
        return result;
    }
    throw HardwareError(ExitCode::unsupported, "Could not enumerate displays in this Windows session");
}

Display panel()
{
    const auto all = displays();
    for (const auto& display : all) {
        if (display.internal) {
            const auto shared = std::count_if(all.begin(), all.end(), [&](const Display& item) {
                return item.name == display.name;
            });
            if (shared == 1) return display;
        }
    }
    throw HardwareError(ExitCode::unsupported, "No independently addressable internal display");
}

bool advanced_color(const Display& display)
{
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO info{};
    info.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO, sizeof(info),
                   display.path.targetInfo.adapterId, display.path.targetInfo.id};
    return DisplayConfigGetDeviceInfo(&info.header) == ERROR_SUCCESS && info.advancedColorEnabled != 0;
}

DEVMODEW current_mode(const Display& display)
{
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (!EnumDisplaySettingsW(display.name.c_str(), ENUM_CURRENT_SETTINGS, &mode)) {
        throw HardwareError(ExitCode::failure, "Could not read the display mode");
    }
    return mode;
}

std::set<DWORD> supported_rates(const Display& display, const DEVMODEW& current)
{
    std::set<DWORD> rates;
    for (DWORD i = 0;; ++i) {
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsW(display.name.c_str(), i, &mode)) break;
        if (mode.dmPelsWidth == current.dmPelsWidth && mode.dmPelsHeight == current.dmPelsHeight &&
            mode.dmBitsPerPel == current.dmBitsPerPel && mode.dmDisplayFlags == current.dmDisplayFlags &&
            mode.dmDisplayFrequency > 1) rates.insert(mode.dmDisplayFrequency);
    }
    return rates;
}

void change_refresh(int hz)
{
    const auto display = panel();
    auto mode = current_mode(display);
    if (!supported_rates(display, mode).contains(static_cast<DWORD>(hz))) {
        throw HardwareError(ExitCode::usage, "Refresh rate is unavailable at the current resolution");
    }
    mode.dmDisplayFrequency = static_cast<DWORD>(hz);
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY | DM_DISPLAYFLAGS;
    if (ChangeDisplaySettingsExW(display.name.c_str(), &mode, nullptr, CDS_TEST, nullptr) != DISP_CHANGE_SUCCESSFUL) {
        throw HardwareError(ExitCode::unsupported, "Display driver rejected the requested refresh rate");
    }
    if (ChangeDisplaySettingsExW(display.name.c_str(), &mode, nullptr, 0, nullptr) != DISP_CHANGE_SUCCESSFUL) {
        throw HardwareError(ExitCode::failure, "Could not change the refresh rate");
    }
    if (current_mode(display).dmDisplayFrequency != static_cast<DWORD>(hz)) {
        throw HardwareError(ExitCode::write_unconfirmed, "Refresh rate readback differs from the request");
    }
    std::cout << hz << " Hz\n";
}

struct MonitorSearch {
    const std::wstring& name;
    HMONITOR monitor = nullptr;
};

BOOL CALLBACK match_monitor(HMONITOR monitor, HDC, LPRECT, LPARAM param)
{
    auto& search = *reinterpret_cast<MonitorSearch*>(param);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, reinterpret_cast<MONITORINFO*>(&info)) && search.name == info.szDevice) {
        search.monitor = monitor;
        return FALSE;
    }
    return TRUE;
}

struct PhysicalMonitor {
    PHYSICAL_MONITOR monitor{};
    explicit PhysicalMonitor(const std::wstring& device)
    {
        MonitorSearch search{device};
        EnumDisplayMonitors(nullptr, nullptr, match_monitor, reinterpret_cast<LPARAM>(&search));
        DWORD count = 0;
        if (!search.monitor || !GetNumberOfPhysicalMonitorsFromHMONITOR(search.monitor, &count) ||
            count != 1 || !GetPhysicalMonitorsFromHMONITOR(search.monitor, 1, &monitor)) {
            throw HardwareError(ExitCode::unsupported, "Display has no unambiguous DDC/CI monitor");
        }
    }
    ~PhysicalMonitor() { DestroyPhysicalMonitor(monitor.hPhysicalMonitor); }
};

std::vector<std::wstring> external_names()
{
    const auto all = displays();
    std::vector<std::wstring> result;
    for (const auto& display : all) {
        if (display.internal) continue;
        if (std::count_if(all.begin(), all.end(), [&](const Display& item) {
                return item.name == display.name;
            }) == 1) result.push_back(display.name);
    }
    return result;
}

unsigned ddc_brightness(unsigned index, int value)
{
    const auto names = external_names();
    if (index < 1 || index > names.size()) {
        throw HardwareError(ExitCode::usage, "External monitor index is unavailable; run display ddc list");
    }
    PhysicalMonitor monitor(names[index - 1]);
    const auto handle = monitor.monitor.hPhysicalMonitor;
    DWORD minimum = 0, current = 0, maximum = 0;
    if (!GetMonitorBrightness(handle, &minimum, &current, &maximum) ||
        minimum >= maximum || current < minimum || current > maximum) {
        throw HardwareError(ExitCode::unsupported, "DDC/CI brightness is unavailable on this monitor");
    }
    const auto range = static_cast<double>(maximum - minimum);
    if (value >= 0) {
        const auto wanted = minimum + static_cast<DWORD>(std::lround(value * range / 100));
        if (!SetMonitorBrightness(handle, wanted)) {
            throw HardwareError(ExitCode::failure, "DDC/CI brightness write failed");
        }
        if (!GetMonitorBrightness(handle, &minimum, &current, &maximum) || current != wanted ||
            minimum >= maximum || current < minimum || current > maximum) {
            throw HardwareError(ExitCode::write_unconfirmed, "Monitor brightness readback did not confirm the write");
        }
    }
    return static_cast<unsigned>(std::lround((current - minimum) * 100.0 / (maximum - minimum)));
}

using Ramp = std::array<std::array<WORD, 256>, 3>;
struct DisplayDc {
    HDC handle;
    explicit DisplayDc(const std::wstring& device) : handle(CreateDCW(L"DISPLAY", device.c_str(), nullptr, nullptr))
    {
        if (!handle) throw HardwareError(ExitCode::unsupported, "Could not open a display device context");
    }
    ~DisplayDc() { DeleteDC(handle); }
};

std::wstring ramp_device;
Ramp baseline{};
Ramp applied{};
std::string eye_care = "off";
bool awake = false;
HANDLE awake_request = nullptr;
std::unique_ptr<ColorLut> color_lut;
std::wstring prior_profile;
std::wstring selected_profile;
std::string color_mode = "off";

void set_awake(bool on)
{
    if (!on) {
        if (!awake_request) {
            awake = false;
            return;
        }
        const auto request = std::exchange(awake_request, nullptr);
        SetLastError(ERROR_SUCCESS);
        const auto display_cleared = PowerClearRequest(request, PowerRequestDisplayRequired);
        const auto display_error = GetLastError();
        SetLastError(ERROR_SUCCESS);
        const auto system_cleared = PowerClearRequest(request, PowerRequestSystemRequired);
        const auto system_error = GetLastError();
        CloseHandle(request);
        awake = false;
        if (!display_cleared || !system_cleared) {
            throw HardwareError(ExitCode::failure,
                "Could not release display sleep inhibition (Windows error " +
                std::to_string(display_cleared ? system_error : display_error) + ")");
        }
        return;
    }
    if (awake_request) {
        awake = true;
        return;
    }
    static wchar_t reason[] = L"Honor Manager keeps the display and system awake";
    REASON_CONTEXT context{};
    context.Version = POWER_REQUEST_CONTEXT_VERSION;
    context.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
    context.Reason.SimpleReasonString = reason;
    SetLastError(ERROR_SUCCESS);
    awake_request = PowerCreateRequest(&context);
    if (!awake_request) {
        throw HardwareError(ExitCode::failure,
            "Could not create sleep inhibition request (Windows error " +
            std::to_string(GetLastError()) + ")");
    }
    SetLastError(ERROR_SUCCESS);
    if (!PowerSetRequest(awake_request, PowerRequestDisplayRequired)) {
        const auto error = GetLastError();
        CloseHandle(awake_request);
        awake_request = nullptr;
        throw HardwareError(ExitCode::failure,
            "Could not enable display sleep inhibition (Windows error " + std::to_string(error) + ")");
    }
    SetLastError(ERROR_SUCCESS);
    if (!PowerSetRequest(awake_request, PowerRequestSystemRequired)) {
        const auto error = GetLastError();
        PowerClearRequest(awake_request, PowerRequestDisplayRequired);
        CloseHandle(awake_request);
        awake_request = nullptr;
        throw HardwareError(ExitCode::failure,
            "Could not enable system sleep inhibition (Windows error " + std::to_string(error) + ")");
    }
    awake = true;
}

void restore_ramp()
{
    if (ramp_device.empty()) return;
    DisplayDc dc(ramp_device);
    Ramp current{};
    if (!GetDeviceGammaRamp(dc.handle, &current)) {
        throw HardwareError(ExitCode::failure, "Could not read display gamma before restoring");
    }
    if (current == applied && !SetDeviceGammaRamp(dc.handle, &baseline)) {
        throw HardwareError(ExitCode::write_unconfirmed, "Display driver did not restore the previous gamma ramp");
    }
    ramp_device.clear();
    eye_care = "off";
}

void set_eye_care(const std::string& mode)
{
    if (mode == "off") {
        restore_ramp();
        return;
    }
    const auto display = panel();
    if (advanced_color(display)) {
        throw HardwareError(ExitCode::unsupported, "Legacy eye-care gamma requires SDR mode");
    }
    if (!ramp_device.empty() && ramp_device != display.name) restore_ramp();
    DisplayDc dc(display.name);
    Ramp current{};
    if (!GetDeviceGammaRamp(dc.handle, &current)) {
        throw HardwareError(ExitCode::unsupported, "Display gamma is unavailable");
    }
    if (ramp_device.empty() || current != applied) baseline = current;
    auto wanted = baseline;
    const auto gain = mode == "cool" ? 0.96850 : mode == "warm" ? 0.81900 : 0.91024;
    for (auto& value : wanted[2]) value = static_cast<WORD>(std::lround(value * gain));
    if (wanted == current && !ramp_device.empty()) {
        eye_care = mode;
        return;
    }
    if (!SetDeviceGammaRamp(dc.handle, &wanted)) {
        throw HardwareError(ExitCode::failure, "Display driver rejected the eye-care gamma ramp");
    }
    ramp_device = display.name;
    applied = wanted;
    if (!GetDeviceGammaRamp(dc.handle, &applied) || applied == current) {
        throw HardwareError(ExitCode::write_unconfirmed, "Display gamma change could not be confirmed");
    }
    eye_care = mode;
}

struct Library {
    HMODULE handle = LoadLibraryExW(L"mscms.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    ~Library() { if (handle) FreeLibrary(handle); }
    template<class T> T function(const char* name) const
    {
        const auto address = handle ? GetProcAddress(handle, name) : nullptr;
        if (!address) throw HardwareError(ExitCode::unsupported, "Windows display color profile API is unavailable");
        return std::bit_cast<T>(address);
    }
};

constexpr UINT system_scope = 0;
constexpr UINT user_scope = 1;
constexpr UINT icc = 0;
constexpr UINT display_profile = 7;

std::wstring read_profile(const Display& display)
{
    using Get = HRESULT (WINAPI*)(UINT, LUID, UINT, UINT, UINT, wchar_t**);
    Library library;
    const auto get = library.function<Get>("ColorProfileGetDisplayDefault");
    // The user association overrides the machine default, but is absent until first set.
    for (const auto scope : {user_scope, system_scope}) {
        wchar_t* raw = nullptr;
        const auto result = get(scope, display.path.sourceInfo.adapterId, display.path.sourceInfo.id,
                                icc, display_profile, &raw);
        std::wstring name = raw ? raw : L"";
        if (raw) LocalFree(raw);
        if (SUCCEEDED(result) && !name.empty()) return name;
    }
    throw HardwareError(ExitCode::failure, "Could not read the display ICC association");
}

std::wstring color_directory()
{
    std::array<wchar_t, MAX_PATH> path{};
    DWORD length = static_cast<DWORD>(path.size());
    if (!GetColorDirectoryW(nullptr, path.data(), &length)) {
        throw HardwareError(ExitCode::failure, "Could not locate the Windows color profile directory");
    }
    return path.data();
}

bool valid_icc_filename(std::string_view name)
{
    return name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ._-()") ==
        std::string::npos && (name.ends_with(".icc") || name.ends_with(".icm"));
}

void set_profile(const std::wstring& profile)
{
    const auto display = panel();
    if (advanced_color(display)) {
        throw HardwareError(ExitCode::unsupported, "Standard ICC association requires SDR mode");
    }
    const auto file = color_directory() + L"\\" + profile;
    if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) {
        throw HardwareError(ExitCode::unsupported, "ICC profile is not installed");
    }
    using Set = HRESULT (WINAPI*)(UINT, const wchar_t*, UINT, UINT, LUID, UINT);
    Library library;
    const auto set = library.function<Set>("ColorProfileSetDisplayDefaultAssociation");
    if (FAILED(set(user_scope, profile.c_str(), icc, display_profile, display.path.sourceInfo.adapterId,
                   display.path.sourceInfo.id))) {
        throw HardwareError(ExitCode::failure, "Windows rejected the ICC profile association");
    }
    const auto observed = read_profile(display);
    if (_wcsicmp(observed.c_str(), profile.c_str()) != 0 && _wcsicmp(observed.c_str(), file.c_str()) != 0) {
        throw HardwareError(ExitCode::write_unconfirmed, "ICC profile readback differs from the request");
    }
}

std::wstring filename(std::wstring path)
{
    const auto separator = path.find_last_of(L"\\/");
    if (separator != std::wstring::npos) path.erase(0, separator + 1);
    return path;
}

void restore_color(const std::wstring& attempted_profile = {})
{
    if (!color_lut) return;
    color_lut->restore();
    const auto current = filename(read_profile(panel()));
    if ((_wcsicmp(current.c_str(), selected_profile.c_str()) == 0 ||
         (!attempted_profile.empty() && _wcsicmp(current.c_str(), attempted_profile.c_str()) == 0)) &&
        _wcsicmp(current.c_str(), prior_profile.c_str()) != 0) set_profile(prior_profile);
    color_lut.reset();
    selected_profile.clear();
    color_mode = "off";
}

void set_color(const std::wstring& profile)
{
    const auto display = panel();
    if (advanced_color(display)) {
        throw HardwareError(ExitCode::unsupported, "Calibrated color modes require SDR mode");
    }
    if (!color_lut) {
        prior_profile = filename(read_profile(display));
        if (prior_profile.empty()) {
            throw HardwareError(ExitCode::unsupported, "No previous ICC association to restore");
        }
        color_lut = std::make_unique<ColorLut>(display.path.targetInfo.id);
    }
    try {
        color_lut->apply(profile);
        set_profile(profile);
        selected_profile = profile;
    } catch (...) {
        try { restore_color(profile); }
        catch (const HardwareError&) {
            throw HardwareError(ExitCode::write_unconfirmed,
                                "Color mode failed and the previous color configuration could not be restored");
        }
        throw;
    }
}

std::string utf8(const std::wstring& text)
{
    if (text.empty()) return {};
    const auto size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                          nullptr, 0, nullptr, nullptr);
    if (size <= 0) throw HardwareError(ExitCode::failure, "Could not encode display name");
    std::string result(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                        result.data(), size, nullptr, nullptr);
    return result;
}

void require_server(bool background)
{
    if (!background) throw HardwareError(ExitCode::usage, "This setting requires a running server");
}

}

void release_display_overrides()
{
    std::exception_ptr failure;
    try { restore_ramp(); } catch (...) { failure = std::current_exception(); }
    try { restore_color(); } catch (...) { if (!failure) failure = std::current_exception(); }
    try { set_awake(false); } catch (...) { if (!failure) failure = std::current_exception(); }
    if (failure) std::rethrow_exception(failure);
}

ipc::Fields display_snapshot(unsigned external_index, bool include_choices)
{
    ipc::Fields fields;
    const auto add = [&](std::string key, std::string value) {
        fields.emplace_back(std::move(key), std::move(value));
    };
    try {
        if (include_choices) {
            for (const auto& name : external_names()) add("external", utf8(name));
        }
    } catch (const HardwareError& error) {
        add("external_error", error.what());
    }
    if (external_index == 0) {
        try {
            const auto target = panel();
            const auto current = current_mode(target);
            add("refresh", std::to_string(current.dmDisplayFrequency));
            if (include_choices) {
                for (auto value : supported_rates(target, current)) add("rate", std::to_string(value));
            }
        } catch (const HardwareError& error) {
            add("refresh_error", error.what());
        }
        try {
            const auto profile = read_profile(panel());
            add("icc", utf8(profile));
            if (color_lut) {
                add("color_profile_matches",
                    _wcsicmp(filename(profile).c_str(), selected_profile.c_str()) == 0 ? "yes" : "no");
            }
        } catch (const HardwareError& error) {
            add("icc_error", error.what());
        }
        if (color_lut) {
            if (const auto matched = color_lut->matches_applied()) {
                add("color_lut_matches", *matched ? "yes" : "no");
            }
        }
        if (!ramp_device.empty()) {
            try {
                const auto target = panel();
                DisplayDc dc(target.name);
                Ramp current{};
                if (GetDeviceGammaRamp(dc.handle, &current)) {
                    add("eye_care_matches", current == applied && ramp_device == target.name ? "yes" : "no");
                }
            } catch (const HardwareError&) {
                // A display change can make the last applied gamma unavailable.
            }
        }
        if (include_choices) try {
            WIN32_FIND_DATAW entry{};
            const auto filter = color_directory() + L"\\*";
            const auto files = FindFirstFileW(filter.c_str(), &entry);
            if (files != INVALID_HANDLE_VALUE) {
                struct Search {
                    HANDLE handle;
                    ~Search() { FindClose(handle); }
                } search{files};
                unsigned options = 0;
                std::size_t option_bytes = 0;
                do {
                    if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                    auto name = utf8(entry.cFileName);
                    if (valid_icc_filename(name)) {
                        option_bytes += name.size() + sizeof("icc_option") + 1;
                        // Leave space in the 16 KiB pipe reply for monitor and refresh-rate data.
                        if (option_bytes > 8192) break;
                        add("icc_option", std::move(name));
                        ++options;
                    }
                } while (options < 128 && FindNextFileW(search.handle, &entry));
            }
        } catch (const HardwareError&) {
            // The current association can still be shown if enumeration is unavailable.
        }
    }
    try {
        const auto brightness = external_index ? ddc_brightness(external_index, -1) : monitor_brightness();
        add("brightness", std::to_string(brightness));
    } catch (const HardwareError& error) {
        add("brightness_error", error.what());
    }
    add("awake", awake ? "on" : "off");
    add("eye_care", eye_care);
    add("color_mode", color_mode);
    return fields;
}

void add_display_commands(CLI::App& app, bool background)
{
    auto* display = app.add_subcommand("display", "Manage internal and external displays");
    display->require_subcommand(1, 1);
    auto* refresh = display->add_subcommand("refresh", "Manage internal display refresh rate");
    refresh->require_subcommand(1, 1);
    refresh->add_subcommand("get")->callback([] { std::cout << current_mode(panel()).dmDisplayFrequency << " Hz\n"; });
    refresh->add_subcommand("list")->callback([] {
        const auto target = panel();
        for (auto hz : supported_rates(target, current_mode(target))) std::cout << hz << " Hz\n";
    });
    number_command(*refresh, "set", "Set refresh rate in Hz", 2, 1000, change_refresh);

    auto* brightness = display->add_subcommand("brightness", "Manage internal display brightness");
    brightness->require_subcommand(1, 1);
    brightness->add_subcommand("get")->callback([] { std::cout << monitor_brightness() << "%\n"; });
    number_command(*brightness, "set", "Set brightness percentage", 0, 100, [](int value) {
        std::cout << monitor_brightness(value) << "%\n";
    });

    auto* ddc = display->add_subcommand("ddc", "Manage external monitor brightness over DDC/CI");
    ddc->require_subcommand(1, 1);
    ddc->add_subcommand("list")->callback([] {
        unsigned index = 0;
        for (const auto& name : external_names()) std::cout << ++index << ' ' << utf8(name) << '\n';
    });
    number_command(*ddc, "get", "Read brightness of monitor INDEX", 1, 64, [](int index) {
        std::cout << ddc_brightness(index, -1) << "%\n";
    });
    auto* ddc_set = ddc->add_subcommand("set", "Set brightness of monitor INDEX to PERCENT");
    auto args = std::make_shared<std::array<int, 2>>();
    ddc_set->add_option("index", (*args)[0])->required()->check(CLI::Range(1, 64));
    ddc_set->add_option("percent", (*args)[1])->required()->check(CLI::Range(0, 100));
    ddc_set->callback([args] { std::cout << ddc_brightness((*args)[0], (*args)[1]) << "%\n"; });

    choice_command(*display, "awake", "Keep the display and system awake until off or server exit",
                   {"on", "off"}, [background](const std::string& mode) {
        require_server(background);
        set_awake(mode == "on");
        std::cout << mode << '\n';
    });
    choice_command(*display, "eye-care", "Set an SDR blue-light reduction preset",
                   {"off", "cool", "standard", "warm"}, [background](const std::string& mode) {
        require_server(background);
        set_eye_care(mode);
        std::cout << eye_care << '\n';
    });

    auto* profiles = display->add_subcommand("icc", "Manage the internal display's installed ICC association");
    profiles->require_subcommand(1, 1);
    profiles->add_subcommand("get")->callback([] { std::cout << utf8(read_profile(panel())) << '\n'; });
    auto name = std::make_shared<std::string>();
    auto* set = profiles->add_subcommand("set", "Associate an installed ICC or ICM filename");
    set->add_option("filename", *name)->required();
    set->callback([name] {
        if (!valid_icc_filename(*name)) {
            throw HardwareError(ExitCode::usage, "Supply an installed .icc or .icm filename without a path");
        }
        if (color_lut) throw HardwareError(ExitCode::usage, "Turn off the active color mode before changing ICC");
        set_profile(std::wstring(name->begin(), name->end()));
        std::cout << *name << '\n';
    });

    const std::map<std::string, std::wstring> modes{
        {"native", L"HonorNative.icc"}, {"srgb", L"Internet_and_Web.icc"}, {"p3", L"Photography.icc"},
        {"cinema-d65", L"Digital_Cinema_P3-D65.icc"}, {"cinema-dci", L"Digital_Cinema_P3-DCI.icc"},
        {"graphic-design", L"Graphic_Design.icc"}, {"hdtv", L"HDTV.icc"}, {"sdtv", L"SDTV_NTSC_Video.icc"},
        {"sdtv-9300", L"SDTV_NTSC_Video(9300K).icc"}, {"sdtv-pal", L"SDTV_PAL_Video.icc"},
        {"printing", L"Photography_and_Printing.icc"}, {"game-pro", L"Game_Pro.icc"},
        {"magic-p3", L"MagicP3.icc"}, {"magic-vivid", L"MagicVivid.icc"}
    };
    std::vector<std::string> choices{"off"};
    for (const auto& entry : modes) choices.push_back(entry.first);
    choice_command(*display, "color", "Apply an HONOR color preset using Intel 3D LUT and ICC",
                   std::move(choices), [background, modes](const std::string& mode) {
        require_server(background);
        if (mode == "off") restore_color();
        else set_color(modes.at(mode));
        color_mode = mode;
        std::cout << mode << '\n';
    });
}

}
