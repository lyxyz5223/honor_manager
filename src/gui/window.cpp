#include "icons/resource.h"
#include "gui/startup_task.hpp"
#include "ipc/local_server.hpp"
#include "log.hpp"

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using honor::ipc::Arguments;
using honor::ipc::Fields;
using honor::ipc::Reply;

constexpr UINT completed = WM_APP + 1;
constexpr UINT tray_event = WM_APP + 2;
constexpr UINT show_settings = WM_APP + 3;
constexpr UINT tray_status_ready = WM_APP + 4;
constexpr UINT startup_finished = WM_APP + 5;
constexpr UINT tray_icon_id = 1;
constexpr wchar_t window_class[] = L"HonorManagerSettings";
constexpr wchar_t window_title[] = L"荣耀硬件设置";
constexpr wchar_t run_key[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t run_value[] = L"HonorManager";
constexpr wchar_t startup_arg[] = L"--startup";
constexpr wchar_t startup_tray_arg[] = L"--startup-tray";
constexpr wchar_t legacy_startup_admin_arg[] = L"--startup-elevated";

enum TrayCommand : UINT {
    tray_open = 1000, tray_exit, tray_exit_and_stop, tray_start, tray_stop, tray_elevate, tray_refresh,
    tray_page_first = 1100, tray_performance_first = 1150, tray_fan_first = 1160, tray_action_first = 1200
};

enum Id {
    title = 100, connection, server_toggle, admin_server, refresh_page,
    nav_battery, nav_performance, nav_display, nav_keyboard, nav_touch, nav_audio, nav_startup, feedback,
    power_label, power_value, charge_label, charge_begin_label, charge_end_label, charge_begin, charge_end, charge_apply,
    preset_label, preset, preset_apply, charge_disable, battery_note,
    charger_label, charger_info, charger_alert,
    performance_label, performance, performance_apply, performance_note,
    lid_label, lid_on, lid_note,
    temperature_label, temperature_value, fan1_label, fan1_value, fan2_label, fan2_value,
    fan_label, fan_level, fan_apply, fan_note,
    monitor_label, monitor_list, brightness_label, brightness, brightness_value,
    display_note, refresh_label, refresh_rate, refresh_apply, awake_on, eye_label, eye_mode,
    eye_apply, color_label, color_mode, color_apply, icc_label, icc_name, icc_apply, icc_note,
    backlight_label, backlight_value, backlight_apply, timeout_label, timeout_value, timeout_apply,
    fn_label, fn_value, fn_apply, keyboard_note,
    screen_label, screen_value, screen_apply, haptics_label, haptics_value, haptics_apply,
    pressure_label, pressure_value, pressure_apply, gesture_label, gesture_value, gesture_switch, gesture_apply,
    touch_note,
    mic_label, mic_value, mic_apply, sync_label, sync_value, sync_apply, sync_note, camera_label, camera_value, camera_apply,
    speaker_label, speaker_value, speaker_apply, pickup_label, pickup_value, pickup_apply, audio_note,
    startup_label, startup_mode, startup_apply, startup_note, startup_status,
    end_id
};

enum Page { battery_page, performance_page, display_page, keyboard_page, touch_page, audio_page, startup_page };
enum class ServerAction { none, start, elevate, stop, stop_and_exit };
enum class LoginLaunch { manual, normal_backend, wait_for_task };

constexpr wchar_t const* page_names[]{
    L"电池", L"性能与开盖", L"显示", L"键盘", L"触控", L"音频与隐私", L"启动设置"
};
constexpr int sidebar = 174;
constexpr int gutter = 24;
constexpr int card_top = 106;
constexpr int content_left = sidebar + gutter;
constexpr COLORREF canvas = RGB(242, 246, 250);
constexpr COLORREF rail = RGB(22, 34, 52);
constexpr COLORREF card = RGB(255, 255, 255);
constexpr COLORREF ink = RGB(24, 39, 57);
constexpr COLORREF muted_ink = RGB(73, 92, 112);

LSTATUS read_startup(wchar_t (&command)[MAX_PATH])
{
    DWORD bytes = sizeof(command);
    return RegGetValueW(HKEY_CURRENT_USER, run_key, run_value, RRF_RT_REG_SZ, nullptr, command, &bytes);
}

LSTATUS save_startup(int selection)
{
    const bool enabled = selection != 0;
    std::wstring command;
    if (enabled) {
        wchar_t path[MAX_PATH]{};
        const auto length = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (length == 0) return static_cast<LSTATUS>(GetLastError());
        if (length >= MAX_PATH) return ERROR_FILENAME_EXCED_RANGE;
        command = L"\"" + std::wstring(path, length) + L"\" " +
                  (selection == 2 ? startup_tray_arg : startup_arg);
        if (command.size() >= MAX_PATH) return ERROR_FILENAME_EXCED_RANGE;
    }
    HKEY key{};
    const auto status = !enabled ?
        RegOpenKeyExW(HKEY_CURRENT_USER, run_key, 0, KEY_SET_VALUE, &key) :
        RegCreateKeyExW(HKEY_CURRENT_USER, run_key, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
    if (!enabled && status == ERROR_FILE_NOT_FOUND) return ERROR_SUCCESS;
    if (status != ERROR_SUCCESS) return status;
    const auto result = !enabled ? RegDeleteValueW(key, run_value) :
        RegSetValueExW(key, run_value, 0, REG_SZ, reinterpret_cast<const BYTE*>(command.c_str()),
                      static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return !enabled && result == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : result;
}

std::wstring wide(std::string_view text)
{
    if (text.empty()) return {};
    const auto count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0);
    if (!count) return std::wstring(text.begin(), text.end());
    std::wstring result(count, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                        result.data(), count);
    return result;
}

std::string narrow(std::wstring_view text)
{
    if (text.empty()) return {};
    const auto count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (!count) return {};
    std::string result(count, '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                        result.data(), count, nullptr, nullptr);
    return result;
}

std::string field(const Fields& fields, std::string_view name)
{
    for (const auto& [key, value] : fields) {
        if (key == name) return value;
    }
    return {};
}

std::optional<int> number(std::string_view text)
{
    int value = 0;
    if (text.empty()) return {};
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()) return {};
    return value;
}

std::optional<int> parse_int(const std::wstring& text)
{
    if (text.empty() || text.size() > 6) return {};
    int value = 0;
    for (const auto ch : text) {
        if (ch < L'0' || ch > L'9') return {};
        value = value * 10 + (ch - L'0');
    }
    return value;
}

bool contains(std::string_view text, std::string_view needle)
{
    return text.find(needle) != std::string_view::npos;
}

std::wstring localize_error(std::string_view raw, int code = 0)
{
    if (raw == "uac_cancelled") return L"已取消管理员授权。";
    if (contains(raw, "access denied") || contains(raw, "rejected access")) return L"此功能需要管理员后台。";
    if (contains(raw, "requires a running server") || contains(raw, "requires the server")) {
        return L"此功能需要后台正在运行。";
    }
    if (contains(raw, "Expected 0 <= start < stop <= 100")) {
        return L"充电起始百分比必须小于结束百分比，且都在 0 到 100 之间。";
    }
    if (contains(raw, "Confirm the supported HONOR power adapter") ||
        contains(raw, "Confirm the original 200 W HONOR adapter")) {
        return L"请确认已接入符合要求的荣耀适配器。";
    }
    if (contains(raw, "requires AC power") || contains(raw, "at least 20%")) {
        return L"此操作需要接通电源且电量至少为 20%。";
    }
    if (contains(raw, "requires DRA-XX") || contains(raw, "HUNTER controls require")) {
        return L"当前机型或 BIOS 版本不支持 HUNTER。";
    }
    if (contains(raw, "Fan presets require")) return L"进入 HUNTER 后才能调节风扇档位。";
    if (contains(raw, "HUNTER mode is active")) return L"当前处于 HUNTER 模式，无法执行此操作。";
    if (contains(raw, "HRESULT")) return L"音频服务不可用或操作被拒绝。";
    if (contains(raw, "Touchscreen")) return L"触摸屏控制暂不可用。";
    if (contains(raw, "ICC")) return L"ICC 配色配置操作失败。";
    if (contains(raw, "display mode") || contains(raw, "display device context")) {
        return L"无法读取或打开显示器。";
    }
    if (contains(raw, "DDC/CI monitor") || contains(raw, "unambiguous DDC")) {
        return L"未找到可唯一控制的外接显示器。";
    }
    if (contains(raw, "color profile API")) return L"Windows 色彩管理接口不可用。";
    if (contains(raw, "No compatible HONOR touchpad")) return L"未找到受支持的荣耀触控板。";
    if (contains(raw, "No supported ACPI touchscreen")) return L"未找到受支持的触摸屏控制器。";
    if (contains(raw, "Multiple touchscreen controllers")) return L"检测到多个触摸屏控制器，无法自动控制。";
    if (contains(raw, "Touchpad report timed out") || contains(raw, "Incomplete touchpad report")) {
        return L"触控板报告未能确认发送，请稍后重试。";
    }
    if (contains(raw, "Refresh rate is unavailable")) return L"当前分辨率不支持该刷新率。";
    if (contains(raw, "Display driver rejected the requested refresh rate")) return L"显示驱动拒绝了该刷新率。";
    if (contains(raw, "Refresh rate readback")) return L"刷新率读回与请求不一致。";
    if (contains(raw, "requires SDR mode")) return L"此功能需要 SDR 显示模式。";
    if (contains(raw, "No independently addressable internal display")) {
        return L"未找到可独立控制的内置显示器。";
    }
    if (contains(raw, "Could not enumerate displays")) return L"无法枚举显示器。";
    if (contains(raw, "No active brightness control interface")) return L"未找到可用的亮度控制接口。";
    if (contains(raw, "Brightness method returned no result")) return L"亮度设置已发送，但未能确认生效。";
    if (contains(raw, "Monitor rejected the brightness")) return L"显示器拒绝了亮度设置。";
    if (contains(raw, "DDC/CI brightness is unavailable")) return L"该外接显示器不支持 DDC/CI 亮度调节。";
    if (contains(raw, "DDC/CI brightness write failed")) return L"外接显示器亮度写入失败。";
    if (contains(raw, "External monitor index is unavailable")) return L"外接显示器已断开或编号无效。";
    if (contains(raw, "ICC profile is not installed")) return L"ICC 配置文件未安装。";
    if (contains(raw, "Turn off the active color mode")) return L"请先关闭当前色彩模式再更改 ICC。";
    if (contains(raw, "No previous ICC association")) return L"没有可恢复的 ICC 配色配置。";
    if (contains(raw, "WMI returned no") || contains(raw, "Honor WMI") ||
        contains(raw, "instance not found")) {
        return L"未找到荣耀固件接口，当前机型或固件可能不支持此功能。";
    }
    if (contains(raw, "timed out")) return L"操作超时，请稍后重试。";
    if (contains(raw, "Firmware rejected command")) return L"固件拒绝了此操作。";
    if (contains(raw, "Firmware response is missing")) return L"固件响应缺少所需数据。";
    if (contains(raw, "Nahimic")) return L"Nahimic 音效服务不可用。";
    if (contains(raw, "Realtek microphone") && contains(raw, "rejected")) {
        return L"麦克风服务拒绝访问，请使用管理员后台。";
    }
    if (contains(raw, "No supported Realtek microphone scene")) return L"未找到受支持的麦克风拾音控制。";
    if (contains(raw, "registry error")) return L"系统中未找到对应的设备设置。";
    if (contains(raw, "Could not read Windows power status")) return L"无法读取 Windows 电源状态。";
    if (contains(raw, "Unknown HONOR camera state")) return L"未知的摄像头状态。";
    if (contains(raw, "An elevated server is already running")) return L"管理员后台已在运行。";
    if (contains(raw, "Server is busy")) return L"后台正忙，请稍后重试。";
    if (contains(raw, "Server is not running")) return L"后台未运行。";
    if (contains(raw, "Elevation requires the same Windows account")) {
        return L"无法在当前账户或会话中启动管理员后台。";
    }
    if (contains(raw, "identity could not be verified") || contains(raw, "Could not verify the current server")) {
        return L"无法验证后台进程身份，请重试。";
    }
    if (contains(raw, "did not release its pipe")) return L"等待旧后台释放通信管道超时，请稍后重试。";
    if (contains(raw, "pipe") || contains(raw, "protocol")) return L"与后台通信失败，请重启后台后再试。";
    switch (code) {
    case 2: return L"当前状态或参数不允许此操作。";
    case 3: return L"此功能需要管理员后台。";
    case 4: return L"当前设备或系统不支持此功能。";
    case 5: return L"固件拒绝了此设置。";
    case 6: return L"设置已发送，但未能确认生效。";
    case 0: return L"此功能当前不可用。";
    default: return L"操作失败，请稍后重试。";
    }
}

std::wstring reply_error(const Reply& reply)
{
    return localize_error(reply.error.empty() ? reply.output : reply.error, reply.code);
}

std::wstring setting_note(const Fields& fields, const char* name)
{
    const auto error = field(fields, name);
    return error.empty() ? std::wstring{} : localize_error(error);
}

std::wstring join_notes(std::initializer_list<std::wstring> parts)
{
    std::wstring result;
    for (const auto& part : parts) {
        if (part.empty()) continue;
        if (!result.empty()) result += L'\n';
        result += part;
    }
    return result;
}

struct Combination {
    const wchar_t* label;
    const char* value;
};
constexpr Combination charge_presets[]{{L"居家 40–70%", "home"}, {L"办公 70–90%", "office"},
                                       {L"出行 95–100%", "travel"}};
constexpr Combination performance_modes[]{{L"智能", "smart"}, {L"高性能", "performance"},
                                          {L"HUNTER", "hunter"}};
constexpr Combination eye_modes[]{{L"关闭", "off"}, {L"偏冷", "cool"}, {L"标准", "standard"},
                                  {L"偏暖", "warm"}};
constexpr Combination color_modes[]{{L"关闭并恢复", "off"}, {L"原生", "native"}, {L"sRGB", "srgb"},
    {L"Display P3", "p3"}, {L"影院 P3-D65", "cinema-d65"}, {L"影院 P3-DCI", "cinema-dci"},
    {L"平面设计", "graphic-design"}, {L"HDTV", "hdtv"}, {L"SDTV NTSC", "sdtv"},
    {L"SDTV 9300K", "sdtv-9300"}, {L"SDTV PAL", "sdtv-pal"}, {L"摄影与印刷", "printing"},
    {L"Game Pro", "game-pro"}, {L"Magic P3", "magic-p3"}, {L"Magic Vivid", "magic-vivid"}};
constexpr Combination switches[]{{L"开启", "on"}, {L"关闭", "off"}};
constexpr Combination gesture_switches[]{{L"启用", "on"}, {L"禁用", "off"}};
constexpr Combination backlight_modes[]{{L"关闭", "off"}, {L"低", "low"}, {L"高", "high"}, {L"自动", "auto"}};
constexpr Combination fn_modes[]{{L"多媒体键", "multimedia"}, {L"标准 F1–F12", "function-keys"}};
constexpr Combination haptics_modes[]{{L"低", "low"}, {L"中", "medium"}, {L"高", "high"}};
constexpr Combination pressure_modes[]{{L"低", "low"}, {L"高", "high"}};
constexpr Combination gestures[]{{L"左边缘调亮度", "brightness"}, {L"右边缘调音量", "volume"},
    {L"双指打开快速设置", "quick-settings"}, {L"角落最小化／关闭窗口", "corners"}};
constexpr Combination mic_modes[]{{L"静音", "muted"}, {L"取消静音", "unmuted"}};
constexpr Combination speaker_modes[]{{L"动态", "smart"}, {L"电影", "movie"}, {L"音乐", "music"},
    {L"游戏", "game"}, {L"通话", "call"}};
constexpr Combination pickup_modes[]{{L"单人", "single"}, {L"多人", "group"}, {L"环境音", "ambient"}};
constexpr Combination brightness_presets[]{{L"25%", "25"}, {L"50%", "50"}, {L"75%", "75"}, {L"100%", "100"}};
constexpr Combination timeout_presets[]{{L"不自动关闭", "0"}, {L"30 秒", "30"}, {L"60 秒", "60"}, {L"120 秒", "120"}};

struct Result {
    int page;
    int monitor;
    Reply snapshot;
    std::optional<Reply> change;
    ServerAction server_action;
};

struct Mailbox {
    std::mutex mutex;
    HWND window = nullptr;
    std::optional<Result> result;
    std::optional<Reply> tray_status;
    std::optional<std::wstring> startup;
};

class Window {
public:
    explicit Window(HWND hwnd) : window_(hwnd) { mailbox_->window = hwnd; }
    ~Window()
    {
        {
            std::lock_guard lock(mailbox_->mutex);
            mailbox_->window = nullptr;
        }
        if (font_) DeleteObject(font_);
        if (heading_) DeleteObject(heading_);
        DeleteObject(canvas_brush_);
        DeleteObject(card_brush_);
    }

    bool initialize(LoginLaunch login)
    {
        taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");
        read_contrast();
        set_dpi(GetDpiForWindow(window_));
        create(title, WC_STATICW, page_names[battery_page]);
        create(connection, WC_STATICW, L"正在检查后台连接…");
        button(server_toggle, L"启动后台");
        button(admin_server, L"管理员启动后台");
        SendMessageW(control(admin_server), BCM_SETSHIELD, 0, TRUE);
        button(refresh_page, L"刷新");
        for (int i = battery_page; i <= startup_page; ++i) {
            create(static_cast<Id>(nav_battery + i), WC_BUTTONW, page_names[i], WS_TABSTOP | BS_OWNERDRAW);
        }
        create(feedback, WC_STATICW, L"");

        label(power_label, L"当前供电");
        label(power_value, L"—");
        label(charge_label, L"充电区间 (%)");
        label(charge_begin_label, L"开始");
        label(charge_end_label, L"结束");
        edit(charge_begin, true, 3);
        edit(charge_end, true, 3);
        button(charge_apply, L"应用区间");
        label(preset_label, L"电池预设");
        combo(preset, charge_presets);
        button(preset_apply, L"应用预设");
        button(charge_disable, L"关闭充电限制");
        label(battery_note, L"");
        label(charger_label, L"充电器");
        label(charger_info, L"—");
        label(charger_alert, L"");
        label(performance_label, L"性能模式");
        combo(performance, performance_modes);
        button(performance_apply, L"应用模式");
        label(performance_note, L"");
        label(lid_label, L"开盖开机");
        create(lid_on, WC_BUTTONW, L"启用开盖开机", WS_TABSTOP | BS_AUTOCHECKBOX);
        label(lid_note, L"");
        label(temperature_label, L"温度");
        label(temperature_value, L"—");
        label(fan1_label, L"风扇 1");
        label(fan1_value, L"—");
        label(fan2_label, L"风扇 2");
        label(fan2_value, L"—");
        label(fan_label, L"HUNTER 风扇档位");
        combo(fan_level);
        for (int level = 1; level <= 5; ++level) add_item(fan_level, std::to_wstring(level) + L" 档");
        button(fan_apply, L"应用档位");
        label(fan_note, L"");

        label(monitor_label, L"显示设备");
        combo(monitor_list);
        add_item(monitor_list, L"笔记本内屏");
        select(monitor_list, 0);
        label(brightness_label, L"屏幕亮度");
        create(brightness, TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_NOTICKS);
        SendMessageW(control(brightness), TBM_SETRANGE, TRUE, MAKELPARAM(0, 100));
        label(brightness_value, L"—");
        label(display_note, L"");
        label(refresh_label, L"刷新率");
        combo(refresh_rate);
        button(refresh_apply, L"应用刷新率");
        create(awake_on, WC_BUTTONW, L"由本程序保持亮屏", WS_TABSTOP | BS_AUTOCHECKBOX);
        label(eye_label, L"护眼模式");
        combo(eye_mode, eye_modes);
        button(eye_apply, L"应用护眼");
        label(color_label, L"色彩模式");
        combo(color_mode, color_modes);
        button(color_apply, L"应用色彩");
        label(icc_label, L"ICC 文件");
        create(icc_name, WC_COMBOBOXW, L"", WS_TABSTOP | WS_VSCROLL |
               CBS_DROPDOWNLIST | CBS_HASSTRINGS | CBS_SORT);
        button(icc_apply, L"应用 ICC");
        label(icc_note, L"");

        option(backlight_label, L"背光亮度", backlight_value, backlight_apply, backlight_modes);
        label(timeout_label, L"背光超时（秒）");
        edit(timeout_value, true, 3);
        button(timeout_apply, L"应用");
        option(fn_label, L"Fn 键模式", fn_value, fn_apply, fn_modes);
        label(keyboard_note, L"");

        option(screen_label, L"触摸屏", screen_value, screen_apply, switches);
        option(haptics_label, L"触控板振动", haptics_value, haptics_apply, haptics_modes);
        option(pressure_label, L"按压力度", pressure_value, pressure_apply, pressure_modes);
        option(gesture_label, L"触控板手势", gesture_value, gesture_apply, gestures);
        combo(gesture_switch, gesture_switches);
        for (auto id : {haptics_value, pressure_value, gesture_value, gesture_switch}) select(id, -1);
        label(touch_note, L"");

        option(mic_label, L"麦克风静音", mic_value, mic_apply, mic_modes);
        option(sync_label, L"麦克风灯跟随静音", sync_value, sync_apply, switches);
        label(sync_note, L"开启后，系统中修改麦克风静音也会更新指示灯。");
        option(camera_label, L"摄像头", camera_value, camera_apply, switches);
        option(speaker_label, L"扬声器音效", speaker_value, speaker_apply, speaker_modes);
        option(pickup_label, L"麦克风拾音", pickup_value, pickup_apply, pickup_modes);
        label(audio_note, L"");
        label(startup_label, L"登录时运行");
        combo(startup_mode);
        add_item(startup_mode, L"关闭自启动");
        add_item(startup_mode, L"收起到托盘并启动普通后台");
        add_item(startup_mode, L"收起到托盘并启动管理员后台");
        button(startup_apply, L"保存");
        label(startup_note, L"保存管理员自启动设置时会请求 UAC 授权。授权成功后，登录时由计划任务启动后台。");
        label(startup_status, L"");

        for (int i = title; i < end_id; ++i) {
            if (!controls_[i - title]) return false;
        }
        apply_fonts();
        show_page();
        layout();
        if (!add_tray_icon() && login != LoginLaunch::manual) {
            SetTimer(window_, 1, 1000, nullptr);
        }
        submit({}, login == LoginLaunch::normal_backend ? ServerAction::start : ServerAction::none,
               login == LoginLaunch::wait_for_task);
        return true;
    }

    void set_dpi(UINT dpi)
    {
        dpi_ = dpi ? dpi : 96;
        if (font_) DeleteObject(font_);
        if (heading_) DeleteObject(heading_);
        font_ = CreateFontW(-scale(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            DEFAULT_PITCH, L"Microsoft YaHei UI");
        heading_ = CreateFontW(-scale(24), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                               DEFAULT_PITCH, L"Microsoft YaHei UI");
        apply_fonts();
    }

    int scale(int units) const { return MulDiv(units, static_cast<int>(dpi_), 96); }

    void layout()
    {
        RECT bounds{};
        GetClientRect(window_, &bounds);
        const auto width = MulDiv(bounds.right, 96, dpi_);
        const auto height = MulDiv(bounds.bottom, 96, dpi_);
        if (width < 700 || height < 550) return;
        place(title, content_left, 22, width - content_left - 324, 36);
        place(connection, content_left, 65, width - content_left - gutter, 23);
        place(server_toggle, width - 319, 25, 83, 34);
        place(admin_server, width - 228, 25, 137, 34);
        place(refresh_page, width - 83, 25, 59, 34);
        for (int i = battery_page; i <= startup_page; ++i) {
            place(static_cast<Id>(nav_battery + i), 13, 87 + 48 * i, sidebar - 26, 40);
        }
        place(feedback, content_left, height - 55, width - content_left - gutter, 48);

        const auto x = content_left + 18;
        const auto input = x + 146;
        const auto action = width - gutter - 18 - 104;
        const auto span = width - gutter - 18 - x;
        const int field_width = action - input - 12;
        const auto row = [&](Id name, Id widget, Id apply, int y) {
            place(name, x, y + 4, 142, 25);
            place(widget, input, y, apply == end_id ? span - (input - x) : field_width, 28);
            if (apply != end_id) place(apply, action, y, 104, 29);
        };
        row(power_label, power_value, end_id, 152);
        place(charge_label, x, 194, 142, 25);
        place(charge_begin_label, input, 165, 54, 22);
        place(charge_end_label, input + 66, 165, 54, 22);
        place(charge_begin, input, 190, 54, 28);
        place(charge_end, input + 66, 190, 54, 28);
        place(charge_apply, action, 190, 104, 29);
        row(preset_label, preset, preset_apply, 228);
        place(charge_disable, input, 266, 132, 29);
        place(battery_note, x, 305, span, 34);
        row(charger_label, charger_info, end_id, 399);
        place(charger_alert, x, 435, span, 49);

        row(performance_label, performance, performance_apply, 152);
        place(performance_note, x, 187, span, 38);
        place(lid_label, x, 231, 142, 25);
        place(lid_on, input, 225, 160, 29);
        place(lid_note, x, 258, span, 34);
        row(temperature_label, temperature_value, end_id, 352);
        row(fan1_label, fan1_value, end_id, 380);
        row(fan2_label, fan2_value, end_id, 408);
        row(fan_label, fan_level, fan_apply, 444);
        place(fan_note, x, 484, span, 41);

        row(monitor_label, monitor_list, end_id, 152);
        place(brightness_label, x, 194, 142, 25);
        const auto brightness_readout = x + span - 50;
        place(brightness, input, 185, brightness_readout - input - 8, 36);
        place(brightness_value, brightness_readout, 194, 50, 25);
        row(refresh_label, refresh_rate, refresh_apply, 228);
        place(awake_on, input, 265, 200, 29);
        place(display_note, x, 301, span, 34);
        row(eye_label, eye_mode, eye_apply, 397);
        row(color_label, color_mode, color_apply, 435);
        row(icc_label, icc_name, icc_apply, 473);
        place(icc_note, x, 505, span, 24);

        row(backlight_label, backlight_value, backlight_apply, 152);
        row(timeout_label, timeout_value, timeout_apply, 195);
        row(fn_label, fn_value, fn_apply, 238);
        place(keyboard_note, x, 280, span, 86);

        row(screen_label, screen_value, screen_apply, 152);
        row(haptics_label, haptics_value, haptics_apply, 238);
        row(pressure_label, pressure_value, pressure_apply, 281);
        row(gesture_label, gesture_value, gesture_apply, 324);
        place(gesture_value, input, 324, field_width - 74, 28);
        place(gesture_switch, input + field_width - 68, 324, 68, 28);
        place(touch_note, x, 366, span, 95);

        row(mic_label, mic_value, mic_apply, 152);
        row(sync_label, sync_value, sync_apply, 195);
        place(sync_note, x, 229, span, 22);
        row(pickup_label, pickup_value, pickup_apply, 258);
        row(speaker_label, speaker_value, speaker_apply, 301);
        row(camera_label, camera_value, camera_apply, 344);
        place(audio_note, x, 386, span, 111);
        row(startup_label, startup_mode, startup_apply, 152);
        place(startup_note, x, 194, span, 46);
        place(startup_status, x, 245, span, 75);
        InvalidateRect(window_, nullptr, FALSE);
    }

    LRESULT handle(UINT msg, WPARAM wparam, LPARAM lparam)
    {
        if (msg == taskbar_created_ && taskbar_created_ != 0) {
            tray_added_ = false;
            if (add_tray_icon()) {
                KillTimer(window_, 1);
            } else {
                tray_retries_ = 0;
                SetTimer(window_, 1, 1000, nullptr);
            }
            return 0;
        }
        switch (msg) {
        case WM_TIMER:
            if (wparam == 1 && (tray_added_ || add_tray_icon() || ++tray_retries_ == 10)) {
                KillTimer(window_, 1);
                if (!tray_added_ && !IsWindowVisible(window_)) restore_window();
            }
            return 0;
        case WM_CLOSE:
            if (tray_added_ || add_tray_icon()) {
                ShowWindow(window_, SW_HIDE);
                if (!tray_hint_shown_) {
                    tray_hint_shown_ = true;
                    notify_tray(L"荣耀硬件设置仍在后台运行。右键或双击托盘图标可重新打开或退出。", false);
                }
            } else {
                DestroyWindow(window_);
            }
            return 0;
        case show_settings:
            restore_window();
            return 0;
        case tray_event:
            if (HIWORD(lparam) == tray_icon_id) {
                switch (LOWORD(lparam)) {
                case WM_CONTEXTMENU:
                    if (!tray_menu_open_) {
                        pending_tray_menu_ = POINT{GET_X_LPARAM(wparam), GET_Y_LPARAM(wparam)};
                        if (busy_) {
                            const auto point = std::exchange(pending_tray_menu_, std::nullopt);
                            show_tray_menu(point->x, point->y);
                        } else {
                            refresh_tray_status(true);
                        }
                    }
                    break;
                case WM_MOUSEMOVE:
                case NIN_POPUPOPEN: refresh_tray_status(); break;
                case WM_LBUTTONUP:
                case NIN_SELECT:
                case NIN_KEYSELECT:
                case NIN_BALLOONUSERCLICK: restore_window(); break;
                }
            }
            return 0;
        case WM_SIZE: layout(); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: paint(); return 0;
        case WM_DRAWITEM:
            if (lparam) { paint_button(*reinterpret_cast<DRAWITEMSTRUCT*>(lparam)); return TRUE; }
            return FALSE;
        case WM_SETTINGCHANGE:
        case WM_SYSCOLORCHANGE:
            read_contrast();
            RedrawWindow(window_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
            break;
        case WM_DPICHANGED: {
            set_dpi(HIWORD(wparam));
            const auto& bounds = *reinterpret_cast<RECT*>(lparam);
            SetWindowPos(window_, nullptr, bounds.left, bounds.top, bounds.right - bounds.left,
                         bounds.bottom - bounds.top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto& info = *reinterpret_cast<MINMAXINFO*>(lparam);
            info.ptMinTrackSize = {scale(760), scale(657)};
            return 0;
        }
        case WM_COMMAND:
            command(LOWORD(wparam), HIWORD(wparam));
            return 0;
        case WM_HSCROLL:
            if (reinterpret_cast<HWND>(lparam) == control(brightness)) {
                set(brightness_value, std::to_wstring(brightness_level()) + L"%");
                if (LOWORD(wparam) == TB_ENDTRACK && !busy_ && brightness_available_) apply_brightness();
            }
            return 0;
        case completed: receive(); return 0;
        case tray_status_ready: receive_tray_status(); return 0;
        case startup_finished: receive_startup(); return 0;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            const auto dc = reinterpret_cast<HDC>(wparam);
            const auto id = GetDlgCtrlID(reinterpret_cast<HWND>(lparam));
            const bool header_or_footer = id == title || id == connection || id == feedback;
            const bool secondary = id == connection || id == feedback || id == battery_note ||
                id == charger_alert || id == performance_note || id == lid_note || id == fan_note ||
                id == display_note || id == icc_note || id == keyboard_note || id == touch_note || id == audio_note ||
                id == startup_note || id == startup_status;
            const auto text_color = id == connection && connected_ ? RGB(13, 109, 87) :
                id == feedback && feedback_error_ ? RGB(176, 32, 24) :
                id == charger_alert && charger_alert_warning_ ? RGB(151, 78, 0) :
                secondary ? muted_ink : ink;
            SetTextColor(dc, high_contrast_ ? GetSysColor(COLOR_WINDOWTEXT) : text_color);
            SetBkColor(dc, high_contrast_ ? GetSysColor(COLOR_WINDOW) : header_or_footer ? canvas : card);
            return reinterpret_cast<LRESULT>(high_contrast_ ? GetSysColorBrush(COLOR_WINDOW) :
                                              header_or_footer ? canvas_brush_ : card_brush_);
        }
        case WM_DESTROY:
            if (tray_added_) {
                auto data = tray_data();
                Shell_NotifyIconW(NIM_DELETE, &data);
            }
            PostQuitMessage(0);
            return 0;
        default: return DefWindowProcW(window_, msg, wparam, lparam);
        }
        return DefWindowProcW(window_, msg, wparam, lparam);
    }

private:
    HWND window_;
    std::array<HWND, end_id - title> controls_{};
    std::shared_ptr<Mailbox> mailbox_ = std::make_shared<Mailbox>();
    HFONT font_ = nullptr;
    HFONT heading_ = nullptr;
    HBRUSH canvas_brush_ = CreateSolidBrush(canvas);
    HBRUSH card_brush_ = CreateSolidBrush(card);
    bool high_contrast_ = false;
    bool feedback_error_ = false;
    bool charger_alert_warning_ = false;
    bool tray_hint_shown_ = false;
    UINT taskbar_created_ = 0;
    bool tray_added_ = false;
    bool tray_menu_open_ = false;
    bool tray_refreshing_ = false;
    bool tray_reading_menu_ = false;
    bool refresh_tray_again_ = false;
    ULONGLONG last_tray_request_ = 0;
    std::optional<POINT> pending_tray_menu_;
    Fields tray_fields_;
    unsigned tray_retries_ = 0;
    UINT dpi_ = 96;
    int page_ = 0;
    int monitor_ = 0;
    bool busy_ = false;
    bool connected_ = false;
    bool administrator_ = false;
    bool battery_available_ = false;
    bool lid_available_ = false;
    bool performance_available_ = false;
    bool hunter_supported_ = false;
    bool fan_ready_ = false;
    std::string current_performance_;
    bool brightness_available_ = false;
    bool refresh_available_ = false;
    bool icc_available_ = false;
    bool backlight_available_ = false;
    bool fn_available_ = false;
    bool screen_available_ = false;
    bool pad_available_ = false;
    bool mic_available_ = false;
    bool camera_available_ = false;
    bool speaker_available_ = false;
    bool pickup_available_ = false;
    int last_brightness_ = -1;
    std::vector<std::string> rates_;
    std::vector<std::string> external_names_;

    HWND control(Id id) const { return controls_[id - title]; }

    NOTIFYICONDATAW tray_data() const
    {
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = window_;
        data.uID = tray_icon_id;
        return data;
    }

    std::wstring tray_tip() const
    {
        std::wstring tip = window_title;
        if (tray_fields_.empty()) return tip + L"\n状态未读取";
        const auto privilege = field(tray_fields_, "privilege");
        tip += privilege == "administrator" ? L"\n后台：管理员" : L"\n后台：已连接";
        const auto mode = field(tray_fields_, "performance");
        tip += L"\n性能：";
        const auto selected = std::find_if(std::begin(performance_modes), std::end(performance_modes),
                                           [&](const auto& entry) { return entry.value == mode; });
        tip += selected == std::end(performance_modes) ? L"未知" : selected->label;
        if (mode == "hunter") {
            const auto fan = field(tray_fields_, "fan_preset");
            tip += fan.empty() ? L" · 风扇档位未知" : L" · 风扇 " + wide(fan) + L" 档";
        }
        const auto percent = field(tray_fields_, "percent");
        if (!percent.empty()) tip += L"\n电量：" + wide(percent) + L"%";
        const auto source = field(tray_fields_, "source");
        if (source == "ac") tip += L" · 已接电源";
        else if (source == "battery") tip += L" · 电池供电";
        const auto brightness = field(tray_fields_, "brightness");
        const auto mic = field(tray_fields_, "mic");
        if (!brightness.empty()) tip += L"\n亮度：" + wide(brightness) + (brightness.ends_with('%') ? L"" : L"%");
        if (mic == "muted" || mic == "unmuted") {
            tip += brightness.empty() ? L"\n" : L" · ";
            tip += mic == "muted" ? L"麦克风静音" : L"麦克风未静音";
        }
        return tip;
    }

    void update_tray_tip()
    {
        if (!tray_added_) return;
        auto data = tray_data();
        data.uFlags = NIF_TIP | NIF_SHOWTIP;
        lstrcpynW(data.szTip, tray_tip().c_str(), static_cast<int>(std::size(data.szTip)));
        Shell_NotifyIconW(NIM_MODIFY, &data);
    }

    void refresh_tray_status(bool immediate = false)
    {
        if (busy_ || tray_menu_open_) return;
        if (tray_refreshing_) {
            if (immediate && !pending_tray_menu_) refresh_tray_again_ = true;
            return;
        }
        const auto now = GetTickCount64();
        if (!immediate && last_tray_request_ && now - last_tray_request_ < 3000) return;
        last_tray_request_ = now;
        tray_refreshing_ = true;
        tray_reading_menu_ = pending_tray_menu_.has_value();
        const auto box = mailbox_;
        try {
            std::thread([box, menu = tray_reading_menu_] {
                Reply status;
                try {
                    status = honor::ipc::request({"gui", menu ? "tray-menu" : "tray"}, menu ? 8000 : 5000);
                } catch (const std::exception&) {
                    status.code = 1;
                }
                std::lock_guard lock(box->mutex);
                if (box->window) {
                    box->tray_status = std::move(status);
                    PostMessageW(box->window, tray_status_ready, 0, 0);
                }
            }).detach();
        } catch (const std::exception&) {
            receive_tray_status();
        }
    }

    void receive_tray_status()
    {
        std::optional<Reply> status;
        {
            std::lock_guard lock(mailbox_->mutex);
            status.swap(mailbox_->tray_status);
        }
        tray_refreshing_ = false;
        if (!busy_) {
            tray_fields_ = status && status->code == 0 ? std::move(status->fields) : Fields{};
            if (!tray_fields_.empty()) {
                const bool was_connected = connected_;
                const bool was_admin = administrator_;
                connected_ = true;
                administrator_ = field(tray_fields_, "privilege") == "administrator";
                if (!was_connected || was_admin != administrator_) {
                    announce_text(connection, administrator_ ? L"●  后台已连接 · 管理员权限" :
                                                              L"●  后台已连接 · 普通权限");
                }
                if (!was_connected) enable_controls();
            } else if (connected_) {
                connected_ = false;
                administrator_ = false;
                announce_text(connection, L"○  后台未连接");
                enable_controls();
            }
            update_tray_tip();
        }
        if (pending_tray_menu_ && !tray_reading_menu_ && !busy_) {
            refresh_tray_status(true);
            return;
        }
        const auto point = std::exchange(pending_tray_menu_, std::nullopt);
        if (point && !busy_) show_tray_menu(point->x, point->y);
        if (std::exchange(refresh_tray_again_, false)) refresh_tray_status(true);
    }

    bool add_tray_icon()
    {
        auto data = tray_data();
        data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        data.uCallbackMessage = tray_event;
        data.hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(window_, GCLP_HICONSM));
        if (!data.hIcon) return false;
        lstrcpynW(data.szTip, tray_tip().c_str(), static_cast<int>(std::size(data.szTip)));
        if (!Shell_NotifyIconW(NIM_ADD, &data)) return false;
        data.uVersion = NOTIFYICON_VERSION_4;
        tray_added_ = Shell_NotifyIconW(NIM_SETVERSION, &data);
        if (!tray_added_) Shell_NotifyIconW(NIM_DELETE, &data);
        return tray_added_;
    }

    void restore_window()
    {
        if (IsIconic(window_)) {
            ShowWindow(window_, SW_RESTORE);
        } else if (!IsWindowVisible(window_)) {
            ShowWindow(window_, IsZoomed(window_) ? SW_SHOWMAXIMIZED : SW_SHOW);
        }
        SetForegroundWindow(window_);
    }

    void notify_tray(const std::wstring& text, bool error) const
    {
        if (!tray_added_ || IsWindowVisible(window_) || text.empty()) return;
        auto data = tray_data();
        data.uFlags = NIF_INFO;
        data.dwInfoFlags = error ? NIIF_WARNING : NIIF_INFO;
        lstrcpynW(data.szInfoTitle, window_title, static_cast<int>(std::size(data.szInfoTitle)));
        lstrcpynW(data.szInfo, text.c_str(), static_cast<int>(std::size(data.szInfo)));
        Shell_NotifyIconW(NIM_MODIFY, &data);
    }

    void show_tray_menu(int x, int y)
    {
        const auto menu = CreatePopupMenu();
        if (!menu) return;
        const auto enabled = [](bool on) { return on ? MF_ENABLED : MF_GRAYED; };
        const bool shortcuts = connected_ && !busy_;
        std::vector<Arguments> actions;
        const auto group = [&](HMENU parent, const wchar_t* label, bool available = true) -> HMENU {
            if (!parent) return nullptr;
            const auto popup = CreatePopupMenu();
            if (!popup) return nullptr;
            if (!AppendMenuW(parent, MF_POPUP | enabled(available), reinterpret_cast<UINT_PTR>(popup), label)) {
                DestroyMenu(popup);
                return nullptr;
            }
            return popup;
        };
        const auto page_link = [&](HMENU parent, Page page, const wchar_t* label) {
            if (parent) AppendMenuW(parent, MF_STRING | enabled(!busy_),
                                    tray_page_first + static_cast<UINT>(page), label);
        };
        const auto add_action = [&](HMENU parent, const wchar_t* label, Arguments request, bool checked = false) {
            if (parent && AppendMenuW(parent, MF_STRING | enabled(shortcuts) | (checked ? MF_CHECKED : 0),
                                      tray_action_first + actions.size(), label)) {
                actions.push_back(std::move(request));
            }
        };
        const auto choices = [&](HMENU parent, const wchar_t* label, std::span<const Combination> items,
                                 const Arguments& prefix, std::string_view current = {}) {
            const auto popup = group(parent, label, shortcuts);
            if (!popup) return;
            for (const auto& item : items) {
                auto request = prefix;
                request.push_back(item.value);
                add_action(popup, item.label, std::move(request), current == item.value);
            }
        };
        AppendMenuW(menu, MF_STRING, tray_open, L"打开设置");
        SetMenuDefaultItem(menu, tray_open, FALSE);
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        const auto battery_menu = group(menu, page_names[battery_page]);
        const auto charge_start = field(tray_fields_, "start");
        const auto charge_stop = field(tray_fields_, "stop");
        const auto charge_preset = charge_start == "40" && charge_stop == "70" ? "home" :
                                   charge_start == "70" && charge_stop == "90" ? "office" :
                                   charge_start == "95" && charge_stop == "100" ? "travel" : "";
        choices(battery_menu, L"电池保护预设", charge_presets, {"battery", "preset"}, charge_preset);
        add_action(battery_menu, L"关闭充电限制", {"battery", "disable"}, charge_start == "0" && charge_stop == "100");
        const auto charge_link = charge_start.empty() || charge_stop.empty() ?
            std::wstring(L"自定义充电区间与供电状态…") :
            L"充电区间（" + wide(charge_start) + L"–" + wide(charge_stop) + L"%）…";
        page_link(battery_menu, battery_page, charge_link.c_str());

        const auto performance_menu = group(menu, page_names[performance_page]);
        const auto current_mode = busy_ ? std::string{} : field(tray_fields_, "performance");
        if (const auto modes = group(performance_menu, L"性能模式", shortcuts)) {
            for (UINT i = 0; i < std::size(performance_modes); ++i) {
                const auto flags = MF_STRING | (current_mode == performance_modes[i].value ? MF_CHECKED : 0);
                AppendMenuW(modes, flags, tray_performance_first + i, performance_modes[i].label);
            }
        }
        if (const auto fans = group(performance_menu, L"HUNTER 风扇档位", shortcuts)) {
            const auto current_fan = current_mode == "hunter" ? number(field(tray_fields_, "fan_preset")) : std::nullopt;
            for (UINT i = 0; i < 5; ++i) {
                const auto label = std::to_wstring(i + 1) + L" 档";
                const auto flags = MF_STRING | (current_fan == static_cast<int>(i + 1) ? MF_CHECKED : 0);
                AppendMenuW(fans, flags, tray_fan_first + i, label.c_str());
            }
        }
        choices(performance_menu, L"开盖开机", switches, {"lid-power", "set"}, field(tray_fields_, "lid"));
        page_link(performance_menu, performance_page, L"查看性能状态、温度与转速…");

        const auto display_menu = group(menu, page_names[display_page]);
        auto brightness = field(tray_fields_, "brightness");
        if (brightness.ends_with('%')) brightness.pop_back();
        const auto brightness_label = brightness.empty() ? std::wstring(L"内屏亮度") :
            L"内屏亮度（" + wide(brightness) + L"%）";
        choices(display_menu, brightness_label.c_str(), brightness_presets, {"display", "brightness", "set"}, brightness);
        choices(display_menu, L"保持亮屏", switches, {"display", "awake"}, field(tray_fields_, "awake"));
        const auto eye = field(tray_fields_, "eye_care");
        choices(display_menu, L"护眼模式", eye_modes, {"display", "eye-care"},
                eye == "off" || field(tray_fields_, "eye_care_matches") == "yes" ? eye : "");
        const auto color = field(tray_fields_, "color_mode");
        choices(display_menu, L"色彩模式", color_modes, {"display", "color"},
                color == "off" || (field(tray_fields_, "color_profile_matches") == "yes" &&
                                   field(tray_fields_, "color_lut_matches") == "yes") ? color : "");
        const auto rate = field(tray_fields_, "refresh");
        const auto display_link = rate.empty() ? std::wstring(L"自定义亮度、外屏、刷新率与 ICC…") :
            L"自定义亮度、外屏、刷新率（" + wide(rate) + L" Hz）与 ICC…";
        page_link(display_menu, display_page, display_link.c_str());

        const auto keyboard_menu = group(menu, page_names[keyboard_page]);
        const auto light = field(tray_fields_, "backlight");
        choices(keyboard_menu, light == "auto" ? L"背光亮度（自动）" : L"背光亮度",
                std::span(backlight_modes).first<3>(), {"backlight", "set"}, light);
        const auto timeout = field(tray_fields_, "backlight_timeout");
        const auto timeout_label = timeout.empty() || timeout == "0" ? std::wstring(L"背光超时") :
            L"背光超时（" + wide(timeout) + L" 秒）";
        choices(keyboard_menu, timeout_label.c_str(), timeout_presets, {"backlight", "timeout"}, timeout);
        choices(keyboard_menu, L"Fn 键模式", fn_modes, {"fn-lock", "set"}, field(tray_fields_, "fn"));
        page_link(keyboard_menu, keyboard_page, L"键盘设置与自定义超时…");

        const auto touch_menu = group(menu, page_names[touch_page]);
        choices(touch_menu, L"触摸屏", switches, {"touchscreen", "set"}, field(tray_fields_, "screen"));
        choices(touch_menu, L"触控板振动", haptics_modes, {"touchpad", "haptics"});
        choices(touch_menu, L"按压力度", pressure_modes, {"touchpad", "pressure"});
        const auto gesture_menu = group(touch_menu, L"触控板手势", shortcuts);
        for (const auto& gesture : gestures) {
            choices(gesture_menu, gesture.label, switches, {"touchpad", "gesture", gesture.value});
        }
        page_link(touch_menu, touch_page, L"触控设置与设备状态…");

        const auto audio_menu = group(menu, page_names[audio_page]);
        choices(audio_menu, L"麦克风静音", mic_modes, {"audio", "mic", "set"}, field(tray_fields_, "mic"));
        choices(audio_menu, L"麦克风灯自动同步", switches, {"audio", "mic", "sync"}, field(tray_fields_, "mic_sync"));
        choices(audio_menu, L"麦克风拾音", pickup_modes, {"audio", "pickup", "set"}, field(tray_fields_, "pickup"));
        choices(audio_menu, L"扬声器音效", speaker_modes, {"audio", "speaker", "set"}, field(tray_fields_, "speaker"));
        choices(audio_menu, L"摄像头", switches, {"camera", "set"}, field(tray_fields_, "camera"));
        page_link(audio_menu, audio_page, L"打开音频与隐私设置…");
        page_link(menu, startup_page, L"启动设置…");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | enabled(!busy_), connected_ ? tray_stop : tray_start,
                    connected_ ? L"停止后台" : L"启动后台");
        AppendMenuW(menu, MF_STRING | enabled(!busy_ && !administrator_), tray_elevate, L"管理员启动后台…");
        AppendMenuW(menu, MF_STRING | enabled(!busy_), tray_refresh, L"刷新后台状态");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | enabled(!busy_), tray_exit, L"退出界面");
        AppendMenuW(menu, MF_STRING | enabled(!busy_), tray_exit_and_stop, L"退出并关闭后台");
        if ((x == -1 && y == -1) || (x == 0 && y == 0)) {
            POINT cursor{};
            GetCursorPos(&cursor);
            x = cursor.x;
            y = cursor.y;
        }
        SetForegroundWindow(window_);
        tray_menu_open_ = true;
        const auto selected = static_cast<UINT>(TrackPopupMenuEx(
            menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, x, y, window_, nullptr));
        tray_menu_open_ = false;
        PostMessageW(window_, WM_NULL, 0, 0);
        DestroyMenu(menu);
        if (selected >= tray_action_first && selected - tray_action_first < actions.size()) {
            if (connected_ && !busy_) submit(std::move(actions[selected - tray_action_first]));
        } else if (selected != 0) {
            tray_command(selected);
        } else {
            auto data = tray_data();
            Shell_NotifyIconW(NIM_SETFOCUS, &data);
        }
    }

    void tray_command(UINT command)
    {
        if (command == tray_open) { restore_window(); return; }
        if (busy_) return;
        if (command >= tray_page_first && command <= tray_page_first + static_cast<UINT>(startup_page)) {
            restore_window();
            open_page(static_cast<int>(command - tray_page_first));
            return;
        }
        if (connected_ && command >= tray_performance_first &&
            command < tray_performance_first + std::size(performance_modes)) {
            apply_performance(static_cast<int>(command - tray_performance_first));
            return;
        }
        if (connected_ && command >= tray_fan_first && command < tray_fan_first + 5) {
            apply_fan(static_cast<int>(command - tray_fan_first + 1));
            return;
        }
        switch (command) {
        case tray_exit: DestroyWindow(window_); return;
        case tray_exit_and_stop: submit({}, ServerAction::stop_and_exit); return;
        case tray_start: submit({}, ServerAction::start); return;
        case tray_stop: submit({}, ServerAction::stop); return;
        case tray_elevate: submit({}, ServerAction::elevate); return;
        case tray_refresh: submit(); return;
        }
    }

    void open_page(int page)
    {
        page_ = page;
        show_page();
        if (page == startup_page) {
            show_feedback(L"", false);
            load_startup();
        } else {
            submit();
        }
    }

    void read_contrast()
    {
        HIGHCONTRASTW settings{};
        settings.cbSize = sizeof(settings);
        high_contrast_ = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(settings), &settings, 0) &&
                         (settings.dwFlags & HCF_HIGHCONTRASTON);
    }

    RECT pixels(int left, int top, int right, int bottom) const
    {
        return {scale(left), scale(top), scale(right), scale(bottom)};
    }

    void rounded(HDC dc, const RECT& bounds, COLORREF fill, COLORREF border, int radius) const
    {
        const auto brush = SelectObject(dc, GetStockObject(DC_BRUSH));
        const auto pen = SelectObject(dc, GetStockObject(DC_PEN));
        SetDCBrushColor(dc, fill);
        SetDCPenColor(dc, border);
        RoundRect(dc, bounds.left, bounds.top, bounds.right, bounds.bottom, scale(radius), scale(radius));
        SelectObject(dc, pen);
        SelectObject(dc, brush);
    }

    void paint()
    {
        PAINTSTRUCT state{};
        const auto dc = BeginPaint(window_, &state);
        RECT bounds{};
        GetClientRect(window_, &bounds);
        FillRect(dc, &bounds, high_contrast_ ? GetSysColorBrush(COLOR_WINDOW) : canvas_brush_);
        const auto rail_color = high_contrast_ ? GetSysColor(COLOR_WINDOW) : rail;
        RECT side{0, 0, scale(sidebar), bounds.bottom};
        SetDCBrushColor(dc, rail_color);
        FillRect(dc, &side, reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        SetBkMode(dc, TRANSPARENT);
        const auto old_font = SelectObject(dc, heading_);
        SetTextColor(dc, high_contrast_ ? GetSysColor(COLOR_WINDOWTEXT) : RGB(247, 250, 255));
        auto brand = pixels(25, 19, sidebar - 12, 59);
        DrawTextW(dc, L"HONOR", -1, &brand, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        SelectObject(dc, font_);
        const auto right = MulDiv(bounds.right, 96, dpi_) - gutter;
        const auto group = [&](int top, int bottom, const wchar_t* caption) {
            rounded(dc, pixels(content_left, top, right, bottom),
                    high_contrast_ ? GetSysColor(COLOR_WINDOW) : card,
                    high_contrast_ ? GetSysColor(COLOR_WINDOWTEXT) : RGB(196, 210, 224), 15);
            auto label = pixels(content_left + 18, top + 10, right - 15, top + 35);
            SetTextColor(dc, high_contrast_ ? GetSysColor(COLOR_WINDOWTEXT) : RGB(28, 80, 133));
            DrawTextW(dc, caption, -1, &label, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        };
        switch (page_) {
        case battery_page: group(card_top, 345, L"电池保护"); group(357, 492, L"适配器"); break;
        case performance_page:
            group(card_top, 298, L"固件设置");
            group(310, 532, L"风扇与温度");
            break;
        case display_page: group(card_top, 341, L"屏幕控制"); group(353, 532, L"色彩与护眼"); break;
        case keyboard_page: group(card_top, 375, L"背光与功能键"); break;
        case touch_page: group(card_top, 192, L"触摸屏控制"); group(200, 470, L"触控板"); break;
        case audio_page: group(card_top, 512, L"麦克风、扬声器与摄像头"); break;
        case startup_page: group(card_top, 336, L"开机自启动"); break;
        }
        SelectObject(dc, old_font);
        EndPaint(window_, &state);
    }

    void paint_button(const DRAWITEMSTRUCT& item) const
    {
        const auto id = static_cast<Id>(item.CtlID);
        const bool navigation = id >= nav_battery && id <= nav_startup;
        const bool active = navigation && id - nav_battery == page_;
        const bool pressed = (item.itemState & ODS_SELECTED) != 0;
        const bool disabled = (item.itemState & ODS_DISABLED) != 0;
        const bool primary = id == refresh_page;
        const auto background = disabled ? (navigation ? rail : RGB(244, 247, 250)) :
            navigation ? (active || pressed ? RGB(38, 64, 93) : rail) :
            primary ? (pressed ? RGB(28, 76, 129) : RGB(34, 96, 162)) :
            pressed ? RGB(222, 236, 250) : RGB(237, 244, 251);
        const auto foreground = disabled ? (navigation ? RGB(125, 143, 164) : RGB(98, 111, 127)) :
            navigation ? RGB(237, 245, 255) : primary ? card : RGB(26, 69, 114);
        const auto dc = item.hDC;
        const auto back = high_contrast_ ? GetSysColor(active || pressed ? COLOR_HIGHLIGHT : COLOR_WINDOW) : background;
        const auto front = high_contrast_ ?
            GetSysColor(disabled ? COLOR_GRAYTEXT : active || pressed ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT) :
            foreground;
        SetDCBrushColor(dc, high_contrast_ ? GetSysColor(COLOR_WINDOW) :
                        navigation ? rail : (id < nav_battery ? canvas : card));
        FillRect(dc, &item.rcItem, reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        rounded(dc, item.rcItem, back, high_contrast_ ? front : back, 10);
        const auto old_font = SelectObject(dc, font_);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, front);
        auto area = item.rcItem;
        if (navigation) area.left += scale(19);
        auto caption = get(id);
        DrawTextW(dc, caption.c_str(), -1, &area, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX |
                                                (navigation ? DT_LEFT : DT_CENTER));
        if (active && !high_contrast_) {
            const RECT mark{item.rcItem.left + scale(5), item.rcItem.top + scale(10),
                            item.rcItem.left + scale(8), item.rcItem.bottom - scale(10)};
            rounded(dc, mark, RGB(125, 194, 255), RGB(125, 194, 255), 3);
        }
        if (item.itemState & ODS_FOCUS) {
            auto focus = item.rcItem;
            InflateRect(&focus, -scale(3), -scale(3));
            DrawFocusRect(dc, &focus);
        }
        SelectObject(dc, old_font);
    }

    HWND create(Id id, const wchar_t* kind, const wchar_t* text, DWORD style = 0, DWORD extended = 0)
    {
        const auto child = CreateWindowExW(extended, kind, text, WS_CHILD | WS_VISIBLE | style,
            0, 0, 0, 0, window_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            GetModuleHandleW(nullptr), nullptr);
        controls_[id - title] = child;
        return child;
    }

    void label(Id id, const wchar_t* text) { create(id, WC_STATICW, text, SS_NOPREFIX); }
    void button(Id id, const wchar_t* text)
    {
        create(id, WC_BUTTONW, text, WS_TABSTOP | (id == admin_server ? BS_PUSHBUTTON : BS_OWNERDRAW));
    }
    void edit(Id id, bool numeric, int limit)
    {
        const auto child = create(id, WC_EDITW, L"", WS_TABSTOP | ES_AUTOHSCROLL |
                                  (numeric ? ES_NUMBER : 0), WS_EX_CLIENTEDGE);
        SendMessageW(child, EM_SETLIMITTEXT, limit, 0);
    }
    void combo(Id id)
    {
        create(id, WC_COMBOBOXW, L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST | CBS_HASSTRINGS);
    }
    template<std::size_t N>
    void combo(Id id, const Combination (&items)[N])
    {
        combo(id);
        for (const auto& item : items) add_item(id, item.label);
        select(id, 0);
    }
    template<std::size_t N>
    void option(Id caption, const wchar_t* label_text, Id value, Id apply, const Combination (&items)[N])
    {
        label(caption, label_text);
        combo(value, items);
        button(apply, L"应用");
    }
    template<std::size_t N>
    void select_value(Id id, const Combination (&items)[N], const std::string& key)
    {
        const auto item = std::find_if(std::begin(items), std::end(items), [&](const auto& entry) {
            return entry.value == key;
        });
        select(id, item == std::end(items) ? -1 : static_cast<int>(item - std::begin(items)));
    }
    template<std::size_t N>
    void apply_value(Id id, const Combination (&items)[N], Arguments command)
    {
        const auto selected = selection(id);
        if (selected < 0 || selected >= static_cast<int>(N)) return;
        command.push_back(items[selected].value);
        submit(std::move(command));
    }
    void add_item(Id id, const std::wstring& text)
    {
        SendMessageW(control(id), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
    }
    void select(Id id, int index) { SendMessageW(control(id), CB_SETCURSEL, index, 0); }
    int selection(Id id) const { return static_cast<int>(SendMessageW(control(id), CB_GETCURSEL, 0, 0)); }
    void set(Id id, const std::wstring& text) { SetWindowTextW(control(id), text.c_str()); }
    std::wstring get(Id id) const
    {
        std::array<wchar_t, 256> buffer{};
        GetWindowTextW(control(id), buffer.data(), static_cast<int>(buffer.size()));
        return buffer.data();
    }
    bool checked(Id id) const { return SendMessageW(control(id), BM_GETCHECK, 0, 0) == BST_CHECKED; }
    void check(Id id, bool on) { SendMessageW(control(id), BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0); }
    int brightness_level() const { return static_cast<int>(SendMessageW(control(brightness), TBM_GETPOS, 0, 0)); }

    void announce_text(Id id, const std::wstring& text)
    {
        if (get(id) == text) return;
        set(id, text);
        if (const auto child = control(id)) {
            NotifyWinEvent(EVENT_OBJECT_NAMECHANGE, child, OBJID_CLIENT, CHILDID_SELF);
        }
    }

    void show_feedback(const std::wstring& text, bool error)
    {
        feedback_error_ = error && !text.empty();
        announce_text(feedback, feedback_error_ ? L"错误：" + text : text);
    }

    void apply_fonts()
    {
        for (int i = title; i < end_id; ++i) {
            if (const auto child = controls_[i - title]) {
                SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(i == title ? heading_ : font_), TRUE);
            }
        }
    }

    void place(Id id, int x, int y, int width, int height)
    {
        wchar_t type[16]{};
        GetClassNameW(control(id), type, 16);
        if (_wcsicmp(type, WC_COMBOBOXW) == 0) height += 175;
        MoveWindow(control(id), scale(x), scale(y), scale(width), scale(height), TRUE);
    }

    void show_page()
    {
        set(title, page_names[page_]);
        for (int id = nav_battery; id <= nav_startup; ++id) {
            InvalidateRect(control(static_cast<Id>(id)), nullptr, FALSE);
        }
        constexpr Id starts[]{power_label, performance_label, monitor_label, backlight_label,
                              screen_label, mic_label, startup_label, end_id};
        for (int page = battery_page; page <= startup_page; ++page) {
            for (int id = starts[page]; id < starts[page + 1]; ++id) {
                ShowWindow(controls_[id - title], page_ == page ? SW_SHOW : SW_HIDE);
            }
        }
        InvalidateRect(window_, nullptr, FALSE);
    }

    void load_startup()
    {
        wchar_t command[MAX_PATH]{};
        const auto result = read_startup(command);
        std::wstring status;
        if (SUCCEEDED(honor::startup::task_status())) {
            select(startup_mode, 2);
            status = std::wstring_view(command).ends_with(L" --startup-tray") ?
                L"当前账户的管理员计划任务和托盘启动项已找到。" :
                L"已找到管理员计划任务，请重新保存以恢复托盘启动项。";
        } else if (result == ERROR_SUCCESS) {
            const std::wstring_view registered(command);
            const bool requires_setup = !registered.ends_with(L" --startup");
            select(startup_mode, requires_setup ? 2 : 1);
            status = requires_setup ? L"已找到旧启动项，请重新保存管理员模式以注册计划任务。" :
                L"当前账户的普通自启动项已注册，可在 Windows「启动应用」中查看。";
        } else {
            select(startup_mode, result == ERROR_FILE_NOT_FOUND ? 0 : -1);
            status = L"当前账户未设置自启动。";
        }
        if (result != ERROR_SUCCESS && result != ERROR_FILE_NOT_FOUND) {
            status = result == ERROR_ACCESS_DENIED ?
                L"读取自启动设置失败：没有权限读取当前账户的启动项。" :
                L"读取自启动设置失败，请稍后重试（Windows 错误 " + std::to_wstring(result) + L"）。";
        }
        announce_text(startup_status, status);
    }

    void enable_controls()
    {
        const auto usable = !busy_ && connected_;
        const auto enable = [&](Id id, bool yes) { EnableWindow(control(id), yes); };
        for (int i = battery_page; i <= startup_page; ++i) {
            enable(static_cast<Id>(nav_battery + i), !busy_);
        }
        set(server_toggle, connected_ ? L"停止后台" : L"启动后台");
        enable(server_toggle, !busy_);
        enable(admin_server, !busy_ && !administrator_);
        enable(refresh_page, !busy_);
        enable(startup_mode, !busy_);
        enable(startup_apply, !busy_);
        for (auto id : {charge_begin, charge_end, charge_apply, preset, charge_disable}) {
            enable(id, usable && battery_available_);
        }
        enable(preset_apply, usable && battery_available_ && selection(preset) >= 0);
        enable(performance, usable && performance_available_);
        enable(performance_apply, usable && can_apply_performance());
        enable(lid_on, usable && lid_available_);
        enable(fan_level, usable && fan_ready_);
        enable(fan_apply, usable && fan_ready_ && selection(fan_level) >= 0);
        enable(monitor_list, usable);
        enable(brightness, usable && brightness_available_);
        enable(refresh_rate, usable && refresh_available_);
        enable(refresh_apply, usable && refresh_available_ && selection(refresh_rate) >= 0);
        for (const auto id : {eye_mode, color_mode}) enable(id, usable && monitor_ == 0);
        enable(eye_apply, usable && monitor_ == 0 && selection(eye_mode) >= 0);
        enable(color_apply, usable && monitor_ == 0 && selection(color_mode) >= 0);
        enable(icc_name, usable && icc_available_);
        enable(icc_apply, usable && icc_available_ && selection(icc_name) >= 0);
        enable(awake_on, usable);
        enable(backlight_value, usable && backlight_available_);
        enable(backlight_apply, usable && backlight_available_ && selection(backlight_value) >= 0);
        for (const auto id : {timeout_value, timeout_apply}) enable(id, usable && backlight_available_);
        for (const auto id : {fn_value}) enable(id, usable && fn_available_);
        enable(fn_apply, usable && fn_available_ && selection(fn_value) >= 0);
        enable(screen_value, usable && screen_available_);
        enable(screen_apply, usable && screen_available_ && selection(screen_value) >= 0);
        const auto pad = usable && pad_available_;
        for (const auto id : {haptics_value, pressure_value, gesture_value, gesture_switch}) enable(id, pad);
        enable(haptics_apply, pad && selection(haptics_value) >= 0);
        enable(pressure_apply, pad && selection(pressure_value) >= 0);
        enable(gesture_apply, pad && selection(gesture_value) >= 0 && selection(gesture_switch) >= 0);
        for (const auto id : {mic_value}) enable(id, usable && mic_available_);
        enable(mic_apply, usable && mic_available_ && selection(mic_value) >= 0);
        for (const auto id : {sync_value}) enable(id, usable);
        enable(sync_apply, usable && selection(sync_value) >= 0);
        for (const auto id : {camera_value}) enable(id, usable && camera_available_);
        enable(camera_apply, usable && camera_available_ && selection(camera_value) >= 0);
        for (const auto id : {speaker_value}) enable(id, usable && speaker_available_);
        enable(speaker_apply, usable && speaker_available_ && selection(speaker_value) >= 0);
        for (const auto id : {pickup_value}) enable(id, usable && pickup_available_);
        enable(pickup_apply, usable && pickup_available_ && selection(pickup_value) >= 0);
    }

    void submit(Arguments action = {}, ServerAction server_action = ServerAction::none,
                bool wait_for_task = false)
    {
        if (busy_) return;
        const bool stopping = server_action == ServerAction::stop || server_action == ServerAction::stop_and_exit;
        busy_ = true;
        enable_controls();
        show_feedback(server_action == ServerAction::elevate ? L"等待 Windows 管理员授权…" :
                      server_action == ServerAction::start ? L"正在启动后台…" :
                      stopping ? L"正在停止后台…" :
                      action.empty() ? L"正在读取状态…" : L"正在应用设置…", false);
        const auto box = mailbox_;
        const auto page = page_;
        const auto monitor = monitor_;
        try {
            std::thread([box, page, monitor, request = std::move(action), server_action, wait_for_task, stopping] {
                Result result{page, monitor, {}, {}, server_action};
                try {
                    if (wait_for_task) {
                        for (int attempt = 0; attempt < 12; ++attempt) {
                            try {
                                if (honor::ipc::request({"server", "privilege"}).code == 0) break;
                            } catch (const std::exception&) {}
                            Sleep(500);
                        }
                    } else try {
                        switch (server_action) {
                        case ServerAction::start: result.change = honor::ipc::start_sibling_server(); break;
                        case ServerAction::elevate: result.change = honor::ipc::elevate_server(); break;
                        case ServerAction::stop: result.change = honor::ipc::request({"server", "stop"}); break;
                        case ServerAction::stop_and_exit: result.change = honor::ipc::stop_if_running(); break;
                        case ServerAction::none:
                            if (!request.empty()) result.change = honor::ipc::request(request);
                            break;
                        }
                    } catch (const std::exception& error) {
                        result.change = Reply{1, {}, error.what()};
                    }
                    if (result.change && server_action != ServerAction::none) {
                        constexpr const char* events[]{"", "server_start", "server_elevate", "server_stop", "exit_and_stop"};
                        honor::log::write(honor::log::Channel::gui, events[static_cast<int>(server_action)],
                                          result.change->error, result.change->code);
                    } else if (result.change && result.change->code != 0) {
                        honor::log::write(honor::log::Channel::gui, "request_failed", {}, result.change->code);
                    }
                    const bool stopped = stopping && result.change && result.change->code == 0;
                    if (!stopped && page == startup_page) {
                        result.snapshot = honor::ipc::request({"server", "privilege"});
                        if (result.snapshot.code == 0) {
                            result.snapshot.fields.emplace_back("privilege", result.snapshot.output);
                        }
                    } else if (!stopped) {
                        constexpr const char* pages[]{"battery", "performance", "display", "keyboard", "touch", "audio"};
                        auto query = Arguments{"gui", pages[page]};
                        if (page == display_page) query.push_back(std::to_string(monitor));
                        result.snapshot = honor::ipc::request(query);
                    }
                } catch (const std::exception& error) {
                    honor::log::write(honor::log::Channel::gui, "refresh_failed", error.what(), 1);
                    result.snapshot = {1, {}, error.what()};
                }
                std::lock_guard lock(box->mutex);
                if (box->window) {
                    box->result = std::move(result);
                    PostMessageW(box->window, completed, 0, 0);
                }
            }).detach();
        } catch (const std::exception& error) {
            busy_ = false;
            enable_controls();
            show_feedback(localize_error(error.what()), true);
            notify_tray(get(feedback), true);
        }
    }

    void receive()
    {
        std::optional<Result> result;
        {
            std::lock_guard lock(mailbox_->mutex);
            result.swap(mailbox_->result);
        }
        if (!result) return;
        if (result->server_action == ServerAction::stop_and_exit && result->change && result->change->code == 0) {
            DestroyWindow(window_);
            return;
        }
        busy_ = false;
        connected_ = result->snapshot.code == 0 && !result->snapshot.fields.empty();
        administrator_ = connected_ && field(result->snapshot.fields, "privilege") == "administrator";
        announce_text(connection, !connected_ ? L"○  后台未连接" :
                        administrator_ ? L"●  后台已连接 · 管理员权限" : L"●  后台已连接 · 普通权限");
        switch (result->page) {
        case battery_page: render_battery(result->snapshot.fields); break;
        case performance_page: render_performance(result->snapshot.fields); break;
        case display_page: render_display(result->snapshot.fields, result->monitor); break;
        case keyboard_page: render_keyboard(result->snapshot.fields); break;
        case touch_page: render_touch(result->snapshot.fields); break;
        case audio_page: render_audio(result->snapshot.fields); break;
        case startup_page: break;
        }
        enable_controls();
        if (!connected_) {
            tray_fields_.clear();
            update_tray_tip();
        } else if (tray_fields_.empty() || result->change) {
            refresh_tray_status(true);
        }
        if (result->change) {
            if (result->change->code == 0) {
                switch (result->server_action) {
                case ServerAction::none:
                    if (result->change->output.starts_with("requested_preset=")) {
                        const auto observed = field(result->snapshot.fields, "fan_preset");
                        const bool verified = result->change->output.find("verified_preset=") != std::string::npos;
                        show_feedback(observed.empty() ?
                            (verified ? L"风扇档位已写入并读回确认。" : L"固件已应答，当前档位未知。") :
                            L"当前读回 " + wide(observed) + L" 档。转速可能滞后，可稍后刷新。", false);
                    } else {
                        show_feedback(result->change->output.find("firmware_acknowledged=true") != std::string::npos ?
                            L"固件已应答。当前值无法读回。" : L"命令已执行。", false);
                    }
                    break;
                case ServerAction::start: show_feedback(L"后台已启动。", false); break;
                case ServerAction::elevate: show_feedback(L"管理员后台已启动。", false); break;
                case ServerAction::stop: show_feedback(L"后台已停止。", false); break;
                case ServerAction::stop_and_exit: break;
                }
            } else {
                show_feedback(reply_error(*result->change), true);
            }
            notify_tray(get(feedback), result->change->code != 0);
        } else if (!connected_) {
            show_feedback(reply_error(result->snapshot), true);
        } else {
            show_feedback(L"", false);
        }
    }

    void receive_startup()
    {
        std::optional<std::wstring> status;
        {
            std::lock_guard lock(mailbox_->mutex);
            status.swap(mailbox_->startup);
        }
        if (!status) return;
        busy_ = false;
        enable_controls();
        announce_text(startup_status, *status);
    }

    void render_battery(const Fields& fields)
    {
        const auto percent = field(fields, "percent");
        const auto source = field(fields, "source");
        set(power_value, (source == "ac" ? L"已接电源" : source == "battery" ? L"电池供电" : L"电源状态未知") +
                         (percent.empty() ? std::wstring{} : L"  ·  " + wide(percent) + L"%"));
        const auto first = field(fields, "start");
        const auto last = field(fields, "stop");
        battery_available_ = !first.empty() && !last.empty();
        set(charge_begin, wide(first));
        set(charge_end, wide(last));
        int current_preset = -1;
        if (first == "40" && last == "70") current_preset = 0;
        if (first == "70" && last == "90") current_preset = 1;
        if (first == "95" && last == "100") current_preset = 2;
        select(preset, current_preset);
        auto battery_status = setting_note(fields, "battery_error");
        if (battery_available_) {
            if (first == "0" && last == "100") battery_status = L"充电限制已关闭。";
            else if (current_preset < 0) battery_status = L"当前使用自定义充电区间。";
        }
        set(battery_note, battery_status);
        const auto adapter = field(fields, "charger_adapter");
        const auto watts = field(fields, "charger_watts");
        if (adapter == "barrel") set(charger_info, L"圆口适配器");
        else if (adapter == "usb-c-pd") set(charger_info, L"USB-C PD · " + wide(watts) + L" W 协商");
        else if (source == "battery") set(charger_info, L"电池供电");
        else if (source == "ac") set(charger_info, L"已接电源 · 接口未知");
        else set(charger_info, L"—");

        const auto warning = field(fields, "charger_warning");
        const auto monitoring = field(fields, "charger_monitor");
        charger_alert_warning_ = false;
        std::wstring alert;
        if (warning == "weak_or_nonstandard") {
            alert = L"固件告警：充电器功率不足或非标配，可能影响性能和充电。";
            charger_alert_warning_ = true;
        } else if (warning == "usb_power_error" || warning == "thunderbolt_power_error") {
            alert = L"固件告警：USB-C 供电异常。";
            charger_alert_warning_ = true;
        } else if (monitoring == "access_denied") {
            alert = L"充电器告警监听需要管理员后台。";
        } else if (monitoring == "unavailable") {
            alert = L"充电器告警监听不可用。";
        }
        announce_text(charger_alert, alert);
        InvalidateRect(control(charger_alert), nullptr, TRUE);
    }

    void render_performance(const Fields& fields)
    {
        current_performance_ = field(fields, "performance");
        hunter_supported_ = field(fields, "hunter_supported") == "yes";
        performance_available_ = current_performance_ == "smart" ||
                                 current_performance_ == "performance" || current_performance_ == "hunter";
        select_value(performance, performance_modes, current_performance_);
        auto note = setting_note(fields, "performance_error");
        if (note.empty() && hunter_supported_) {
            note = current_performance_ == "hunter" ? L"退出 HUNTER 时，可直接切换到智能或高性能。" :
                   L"进入 HUNTER 需接入支持的荣耀适配器。";
        }
        set(performance_note, note);
        const auto lid = field(fields, "lid");
        lid_available_ = lid == "on" || lid == "off";
        check(lid_on, lid == "on");
        set(lid_note, setting_note(fields, "lid_error"));
        const auto reading = [&](const char* key, const wchar_t* unit) {
            const auto value = field(fields, key);
            return value.empty() ? std::wstring(L"—") : wide(value) + unit;
        };
        set(temperature_value, L"CPU " + reading("cpu_c", L" °C") + L"   ·   电池 " + reading("battery_c", L" °C"));
        set(fan1_value, L"实际 " + reading("fan1_actual", L" RPM") +
                        L"   ·   目标 " + reading("fan1_target", L" RPM"));
        set(fan2_value, L"实际 " + reading("fan2_actual", L" RPM") +
                        L"   ·   目标 " + reading("fan2_target", L" RPM"));
        fan_ready_ = hunter_supported_ && current_performance_ == "hunter" && field(fields, "fan_power") == "ready";
        const auto preset = number(field(fields, "fan_preset"));
        select(fan_level, preset && *preset >= 1 && *preset <= 5 ? *preset - 1 : -1);
        auto fan_status = setting_note(fields, "fan1_error");
        if (fan_status.empty()) fan_status = setting_note(fields, "fan2_error");
        if (fan_status.empty()) fan_status = setting_note(fields, "temperature_error");
        if (fan_status.empty() && connected_) {
            if (!hunter_supported_) fan_status = L"此机型或固件版本未开放 HUNTER 档位设置。";
            else if (current_performance_ != "hunter") fan_status = L"进入 HUNTER 后可调节档位。";
            else if (!fan_ready_) fan_status = L"调节档位需要接通电源，且电量至少为 20%。";
            else if (!preset) fan_status = L"当前档位未知。4–5 档需要原装荣耀 200 W 适配器。";
            else fan_status = L"当前 " + std::to_wstring(*preset) + L" 档。4–5 档需要原装荣耀 200 W 适配器。";
        }
        set(fan_note, fan_status);
    }

    bool can_apply_performance() const
    {
        if (!performance_available_) return false;
        const auto target = selection(performance);
        if (target == 2) return hunter_supported_ &&
                                (current_performance_ == "smart" || current_performance_ == "performance");
        if (current_performance_ == "hunter") return hunter_supported_ && (target == 0 || target == 1);
        return target == 0 || target == 1;
    }

    void apply_performance(int target)
    {
        Arguments command{"performance", "select", performance_modes[target].value};
        if (target == 2) {
            const auto accepted = MessageBoxW(window_,
                L"请确认已接入荣耀原装 200 W 适配器，或荣耀 135 W PD 适配器。",
                L"进入 HUNTER", MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2);
            if (accepted != IDOK) return;
            command.push_back("--confirm-oem-adapter");
        }
        submit(std::move(command));
    }

    void apply_fan(int level)
    {
        const auto note = level >= 4 ?
            L"4–5 档需要原装荣耀 200 W 适配器。请确认已接入。" :
            L"请确认已接入原装荣耀 200 W 适配器或荣耀 135 W PD 适配器。";
        if (MessageBoxW(window_, note, L"应用 HUNTER 风扇档位",
                        MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) == IDOK) {
            submit({"performance", "fan", "set", std::to_string(level),
                    level >= 4 ? "--confirm-original-200w" : "--confirm-oem-adapter"});
        }
    }

    void render_keyboard(const Fields& fields)
    {
        const auto light = field(fields, "backlight");
        const auto fn = field(fields, "fn");
        backlight_available_ = !light.empty();
        fn_available_ = !fn.empty();
        select_value(backlight_value, backlight_modes, light);
        set(timeout_value, wide(field(fields, "backlight_timeout")));
        select_value(fn_value, fn_modes, fn);
        set(keyboard_note, join_notes({setting_note(fields, "backlight_error"),
                                       setting_note(fields, "backlight_timeout_error"),
                                       setting_note(fields, "fn_error")}));
    }

    void render_touch(const Fields& fields)
    {
        const auto screen = field(fields, "screen");
        screen_available_ = !screen.empty();
        pad_available_ = field(fields, "pad") == "available";
        select_value(screen_value, switches, screen);
        set(touch_note, join_notes({setting_note(fields, "screen_error"),
                                    setting_note(fields, "pad_error"),
                                    pad_available_ ? L"触控板振动、按压力度和手势不会读回当前值，只确认报告发送；请选择后点击“应用”。" : L""}));
    }

    void render_audio(const Fields& fields)
    {
        const auto mic = field(fields, "mic");
        const auto camera = field(fields, "camera");
        const auto speaker = field(fields, "speaker");
        const auto pickup = field(fields, "pickup");
        mic_available_ = !mic.empty();
        camera_available_ = !camera.empty();
        speaker_available_ = !speaker.empty();
        pickup_available_ = !pickup.empty();
        select_value(mic_value, mic_modes, mic);
        select_value(sync_value, switches, field(fields, "mic_sync"));
        select_value(camera_value, switches, camera);
        select_value(speaker_value, speaker_modes, speaker);
        select_value(pickup_value, pickup_modes, pickup);
        set(audio_note, join_notes({setting_note(fields, "mic_error"),
                                    setting_note(fields, "camera_error"),
                                    setting_note(fields, "speaker_error"),
                                    setting_note(fields, "pickup_error")}));
    }

    void render_display(const Fields& fields, int requested)
    {
        const auto previous = external_names_;
        external_names_.clear();
        rates_.clear();
        SendMessageW(control(monitor_list), CB_RESETCONTENT, 0, 0);
        add_item(monitor_list, L"笔记本内屏");
        SendMessageW(control(refresh_rate), CB_RESETCONTENT, 0, 0);
        for (const auto& [key, value] : fields) {
            if (key == "external") {
                external_names_.push_back(value);
                add_item(monitor_list, L"外接显示器  " + wide(value));
            } else if (key == "rate") {
                rates_.push_back(value);
                add_item(refresh_rate, wide(value) + L" Hz");
            }
        }
        monitor_ = requested <= static_cast<int>(external_names_.size()) ? requested : 0;
        if (requested > 0 && previous != external_names_) monitor_ = 0;
        select(monitor_list, monitor_);
        const auto level = monitor_ == requested ? number(field(fields, "brightness")) : std::nullopt;
        brightness_available_ = level && *level >= 0 && *level <= 100;
        last_brightness_ = brightness_available_ ? *level : -1;
        SendMessageW(control(brightness), TBM_SETPOS, TRUE, std::max(0, last_brightness_));
        set(brightness_value, brightness_available_ ? std::to_wstring(last_brightness_) + L"%" : L"—");
        const auto active = std::find(rates_.begin(), rates_.end(), field(fields, "refresh"));
        refresh_available_ = monitor_ == 0 && !rates_.empty();
        select(refresh_rate, active == rates_.end() ? -1 : static_cast<int>(active - rates_.begin()));
        check(awake_on, field(fields, "awake") == "on");
        const auto eye = field(fields, "eye_care");
        const auto eye_matches = field(fields, "eye_care_matches");
        select_value(eye_mode, eye_modes, eye == "off" || eye_matches == "yes" ? eye : "");
        const auto active_color = field(fields, "color_mode");
        const auto color_matches = field(fields, "color_profile_matches");
        const auto color_lut_matches = field(fields, "color_lut_matches");
        select_value(color_mode, color_modes, active_color == "off" ||
            (color_matches == "yes" && color_lut_matches == "yes") ? active_color : "");
        const auto icc = field(fields, "icc");
        const auto slash = icc.find_last_of("\\/");
        const auto icc_file = wide(slash == std::string::npos ? icc : icc.substr(slash + 1));
        SendMessageW(control(icc_name), CB_RESETCONTENT, 0, 0);
        bool has_icc_choices = false;
        for (const auto& [key, value] : fields) {
            if (key != "icc_option") continue;
            add_item(icc_name, wide(value));
            has_icc_choices = true;
        }
        if (!icc_file.empty()) {
            const auto text = reinterpret_cast<LPARAM>(icc_file.c_str());
            const auto existing = SendMessageW(control(icc_name), CB_FINDSTRINGEXACT,
                                               static_cast<WPARAM>(-1), text);
            const auto index = existing == CB_ERR ? SendMessageW(control(icc_name), CB_ADDSTRING, 0, text) : existing;
            select(icc_name, static_cast<int>(index));
        }
        icc_available_ = monitor_ == 0 && has_icc_choices && active_color == "off";
        std::wstring profile_note;
        if (connected_ && monitor_ == 0) {
            if (color_matches == "no" || color_lut_matches == "no") {
                profile_note = L"当前屏幕色彩与本程序应用的色彩模式不一致。";
            } else if (!active_color.empty() && active_color != "off" &&
                       (color_matches.empty() || color_lut_matches.empty())) {
                profile_note = L"无法确认当前色彩模式仍然生效。";
            } else if (!active_color.empty() && active_color != "off") {
                profile_note = L"关闭当前色彩模式后可更改 ICC。";
            } else if (!has_icc_choices) {
                profile_note = L"没有找到可选的已安装 ICC 配置。";
            }
        }
        set(icc_note, profile_note);
        auto note = setting_note(fields, "brightness_error");
        if (note.empty()) note = setting_note(fields, "refresh_error");
        if (note.empty() && monitor_ == 0 && !eye.empty() && eye != "off" && eye_matches != "yes") {
            note = eye_matches == "no" ? L"当前伽马与本程序应用的护眼模式不一致。" : L"无法读回当前护眼伽马。";
        }
        if (note.empty() && connected_ && monitor_ != 0) {
            note = L"外接显示器仅支持亮度调节（DDC/CI）。";
        }
        set(display_note, monitor_ != requested ? L"显示设备已变化，请刷新后再调节。" : note);
    }

    void apply_brightness()
    {
        const auto value = brightness_level();
        if (value == last_brightness_) return;
        submit(monitor_ == 0 ? Arguments{"display", "brightness", "set", std::to_string(value)} :
            Arguments{"display", "ddc", "set", std::to_string(monitor_), std::to_string(value)});
    }

    void command(int id, int notification)
    {
        if (busy_) return;
        if (id >= nav_battery && id <= nav_startup && notification == BN_CLICKED) {
            const auto next = id - nav_battery;
            if (next != page_) open_page(next);
            return;
        }
        if (id == server_toggle && notification == BN_CLICKED) {
            submit({}, connected_ ? ServerAction::stop : ServerAction::start);
            return;
        }
        if (id == admin_server && notification == BN_CLICKED) { submit({}, ServerAction::elevate); return; }
        if (id == refresh_page && notification == BN_CLICKED) {
            if (page_ == startup_page) {
                show_feedback(L"", false);
                load_startup();
            } else {
                submit();
            }
            return;
        }
        if (id == startup_apply && notification == BN_CLICKED) {
            const auto mode = selection(startup_mode);
            if (mode < 0) {
                announce_text(startup_status, L"请先选择要保存的启动方式。");
                return;
            }
            if (busy_) return;
            busy_ = true;
            enable_controls();
            announce_text(startup_status, mode == 2 ? L"正在申请管理员授权以注册计划任务…" : L"正在保存自启动设置…");
            const auto box = mailbox_;
            try {
                std::thread([box, mode] {
                    std::wstring status;
                    try {
                        const bool had_task = SUCCEEDED(honor::startup::task_status());
                        wchar_t previous[MAX_PATH]{};
                        const auto read_result = read_startup(previous);
                        const bool was_admin = read_result == ERROR_SUCCESS &&
                            (std::wstring_view(previous).ends_with(L" --startup-tray") ||
                             std::wstring_view(previous).ends_with(L" --startup-elevated"));
                        HRESULT task_result = S_OK;
                        try {
                            if (mode == 2 || had_task || was_admin) {
                                task_result = honor::startup::configure_task(mode == 2);
                            }
                        } catch (const std::exception& error) {
                            honor::log::write(honor::log::Channel::gui, "startup_task_failed", error.what(), 1);
                            status = L"保存管理员自启动失败：" + localize_error(error.what());
                        }
                        if (status.empty() && FAILED(task_result)) {
                            honor::log::write(honor::log::Channel::gui, "startup_task_failed", {}, task_result);
                            if (task_result == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
                                status = L"已取消管理员授权，未保存自启动设置。";
                            } else if (task_result == HRESULT_FROM_WIN32(ERROR_INVALID_OWNER)) {
                                status = L"请用当前登录账户授权。使用另一个管理员账户时无法为当前账户注册任务。";
                            } else if (task_result == HRESULT_FROM_WIN32(ERROR_INSTALL_SOURCE_ABSENT)) {
                                status = L"注册任务失败：未找到同目录的 honormanager.exe，请重新安装程序。";
                            } else if (task_result == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)) {
                                status = L"注册管理员自启动失败：程序所在目录可被普通用户写入，请将程序安装到受保护目录（如 Program Files）。";
                            } else {
                                status = L"申请授权或注册计划任务失败，请稍后重试或查看运行日志。";
                            }
                        }
                        if (status.empty()) {
                            const auto result = save_startup(mode);
                            honor::log::write(honor::log::Channel::gui, "startup_settings",
                                              mode == 2 ? "administrator" : mode == 1 ? "standard" : "disabled", result);
                            if (result != ERROR_SUCCESS && mode == 2 && !had_task) {
                                try { honor::startup::configure_task(false); } catch (...) {}
                            }
                            if (result == ERROR_SUCCESS) {
                                status = mode == 2 ? L"管理员计划任务和托盘启动项已保存，下次登录生效。" :
                                    mode == 1 ? L"普通自启动已注册。下次登录生效，无需 UAC 或计划任务。" :
                                                L"已关闭当前账户的自启动。";
                            } else if (result == ERROR_ACCESS_DENIED) {
                                status = L"保存自启动设置失败：没有权限写入当前账户的启动项。";
                            } else {
                                status = L"保存自启动设置失败，请稍后重试（Windows 错误 " + std::to_wstring(result) + L"）。";
                            }
                        }
                    } catch (const std::exception& error) {
                        honor::log::write(honor::log::Channel::gui, "startup_settings_failed", error.what(), 1);
                        status = L"保存自启动设置失败，请稍后重试或查看运行日志。";
                    } catch (...) {
                        status = L"保存自启动设置失败，请稍后重试或查看运行日志。";
                    }
                    std::lock_guard lock(box->mutex);
                    if (box->window) {
                        box->startup = std::move(status);
                        PostMessageW(box->window, startup_finished, 0, 0);
                    }
                }).detach();
            } catch (const std::exception& error) {
                busy_ = false;
                enable_controls();
                honor::log::write(honor::log::Channel::gui, "startup_task_failed", error.what(), 1);
                announce_text(startup_status, L"无法启动保存任务，请稍后重试。");
            }
            return;
        }
        if (!connected_) return;
        if (id == monitor_list && notification == CBN_SELCHANGE) {
            monitor_ = std::max(0, selection(monitor_list));
            submit();
            return;
        }
        if (notification == CBN_SELCHANGE) {
            enable_controls();
            return;
        }
        if (notification != BN_CLICKED) return;
        if (id == charge_apply) {
            const auto start = parse_int(get(charge_begin));
            const auto stop = parse_int(get(charge_end));
            if (!start || !stop || *stop > 100 || *start >= *stop) {
                announce_text(battery_note, L"请输入有效区间：开始百分比必须小于结束百分比，且都在 0 到 100 之间。");
                SetFocus(control(start ? charge_end : charge_begin));
                return;
            }
            submit({"battery", "set", "--start", std::to_string(*start), "--stop", std::to_string(*stop)});
        } else if (id == preset_apply) {
            const auto selected = selection(preset);
            if (selected >= 0) submit({"battery", "preset", charge_presets[selected].value});
        } else if (id == charge_disable) {
            submit({"battery", "disable"});
        } else if (id == performance_apply) {
            if (can_apply_performance()) apply_performance(selection(performance));
        } else if (id == fan_apply) {
            const auto level = selection(fan_level) + 1;
            if (fan_ready_ && level >= 1 && level <= 5) apply_fan(level);
        } else if (id == lid_on) {
            submit({"lid-power", "set", checked(lid_on) ? "on" : "off"});
        } else if (id == refresh_apply) {
            const auto selected = selection(refresh_rate);
            if (selected >= 0 && selected < static_cast<int>(rates_.size())) {
                submit({"display", "refresh", "set", rates_[selected]});
            }
        } else if (id == awake_on) {
            submit({"display", "awake", checked(awake_on) ? "on" : "off"});
        } else if (id == eye_apply) {
            const auto selected = selection(eye_mode);
            if (selected >= 0) submit({"display", "eye-care", eye_modes[selected].value});
        } else if (id == color_apply) {
            const auto selected = selection(color_mode);
            if (selected >= 0) submit({"display", "color", color_modes[selected].value});
        } else if (id == icc_apply) {
            const auto profile = narrow(get(icc_name));
            if (!profile.empty()) {
                submit({"display", "icc", "set", profile});
            }
        } else if (id == backlight_apply) {
            apply_value(backlight_value, backlight_modes, {"backlight", "set"});
        } else if (id == timeout_apply) {
            const auto seconds = parse_int(get(timeout_value));
            if (!seconds || *seconds > 300) {
                announce_text(keyboard_note, L"请输入 0 到 300 之间的秒数（0 表示不自动关闭）。");
                SetFocus(control(timeout_value));
                return;
            }
            submit({"backlight", "timeout", std::to_string(*seconds)});
        } else if (id == fn_apply) {
            apply_value(fn_value, fn_modes, {"fn-lock", "set"});
        } else if (id == screen_apply) {
            apply_value(screen_value, switches, {"touchscreen", "set"});
        } else if (id == haptics_apply) {
            apply_value(haptics_value, haptics_modes, {"touchpad", "haptics"});
        } else if (id == pressure_apply) {
            apply_value(pressure_value, pressure_modes, {"touchpad", "pressure"});
        } else if (id == gesture_apply) {
            const auto selected = selection(gesture_value);
            if (selected >= 0) apply_value(gesture_switch, gesture_switches, {"touchpad", "gesture", gestures[selected].value});
        } else if (id == mic_apply) {
            apply_value(mic_value, mic_modes, {"audio", "mic", "set"});
        } else if (id == sync_apply) {
            apply_value(sync_value, switches, {"audio", "mic", "sync"});
        } else if (id == camera_apply) {
            apply_value(camera_value, switches, {"camera", "set"});
        } else if (id == speaker_apply) {
            apply_value(speaker_value, speaker_modes, {"audio", "speaker", "set"});
        } else if (id == pickup_apply) {
            apply_value(pickup_value, pickup_modes, {"audio", "pickup", "set"});
        }
    }
};

LRESULT CALLBACK procedure(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    auto* window = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_CREATE) {
        try {
            auto created = std::make_unique<Window>(hwnd);
            const auto context = reinterpret_cast<const CREATESTRUCTW*>(lparam)->lpCreateParams;
            const auto login = context ? *static_cast<const LoginLaunch*>(context) : LoginLaunch::manual;
            if (!created->initialize(login)) return -1;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(created.release()));
            return 0;
        } catch (const std::exception&) {
            return -1;
        }
    }
    if (msg == WM_NCDESTROY && window) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        delete window;
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
    return window ? window->handle(msg, wparam, lparam) : DefWindowProcW(hwnd, msg, wparam, lparam);
}

}

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int show)
{
    LoginLaunch login = LoginLaunch::manual;
    int count = 0;
    if (const auto args = CommandLineToArgvW(GetCommandLineW(), &count)) {
        const auto option = count >= 2 ? std::wstring_view(args[1]) : std::wstring_view{};
        if (count == 3 && (option == L"--add-startup-task" || option == L"--remove-startup-task")) {
            const std::wstring sid(args[2]);
            const bool enabled = option == L"--add-startup-task";
            LocalFree(args);
            try { return honor::startup::run_task_helper(enabled, sid); }
            catch (const std::exception&) { return E_FAIL; }
        }
        if (count == 2) {
            if (option == L"--scheduled-startup" || option == L"--scheduled-backend") {
                LocalFree(args);
                try { return honor::startup::run_scheduled_backend(); }
                catch (const std::exception&) { return E_FAIL; }
            }
            if (option == startup_arg) login = LoginLaunch::normal_backend;
            if (option == startup_tray_arg || option == legacy_startup_admin_arg) {
                login = LoginLaunch::wait_for_task;
            }
        }
        LocalFree(args);
    }
    if (const auto existing = FindWindowW(window_class, window_title)) {
        if (login != LoginLaunch::manual) return 0;
        DWORD owner = 0;
        GetWindowThreadProcessId(existing, &owner);
        if (owner != 0) AllowSetForegroundWindow(owner);
        return PostMessageW(existing, show_settings, 0, 0) ? 0 : 1;
    }
    honor::log::write(honor::log::Channel::gui, "starting",
                      login == LoginLaunch::manual ? "manual" : "logon");
    INITCOMMONCONTROLSEX controls{sizeof(INITCOMMONCONTROLSEX), ICC_WIN95_CLASSES | ICC_BAR_CLASSES};
    if (!InitCommonControlsEx(&controls)) return 1;
    WNDCLASSEXW klass{};
    klass.cbSize = sizeof(klass);
    klass.hInstance = instance;
    klass.lpfnWndProc = procedure;
    klass.lpszClassName = window_class;
    klass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    klass.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    const auto load_icon = [instance](int width, int height) {
        return static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_HONORMANAGER), IMAGE_ICON,
                                            GetSystemMetrics(width), GetSystemMetrics(height), LR_SHARED));
    };
    klass.hIcon = load_icon(SM_CXICON, SM_CYICON);
    klass.hIconSm = load_icon(SM_CXSMICON, SM_CYSMICON);
    if (!RegisterClassExW(&klass)) return 1;
    const auto dpi = GetDpiForSystem();
    const auto hwnd = CreateWindowExW(WS_EX_CONTROLPARENT, window_class, window_title,
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
        MulDiv(900, dpi, 96), MulDiv(677, dpi, 96), nullptr, nullptr, instance, &login);
    if (!hwnd) {
        honor::log::write(honor::log::Channel::gui, "window_creation_failed", {}, GetLastError());
        return 1;
    }
    if (login == LoginLaunch::manual) ShowWindow(hwnd, show);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    honor::log::write(honor::log::Channel::gui, "stopped", {}, static_cast<long>(message.wParam));
    return static_cast<int>(message.wParam);
}
