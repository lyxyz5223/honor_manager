#include "cli/audio_commands.hpp"
#include "log.hpp"
#include "cli/device_options.hpp"
#include "hardware/honor_wmi.hpp"

#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>

#include <atomic>
#include <future>
#include <iostream>
#include <map>
#include <thread>

#ifdef _MSC_VER
// The Windows SDK only declares the MMDevice API GUIDs for MSVC; MinGW's
// headers define them inline, so MSVC builds must supply the definitions.
EXTERN_C const IID IID_IMMNotificationClient = __uuidof(IMMNotificationClient);
EXTERN_C const IID IID_IMMDeviceEnumerator = __uuidof(IMMDeviceEnumerator);
EXTERN_C const CLSID CLSID_MMDeviceEnumerator = __uuidof(MMDeviceEnumerator);
EXTERN_C const IID IID_IAudioEndpointVolume = __uuidof(IAudioEndpointVolume);
EXTERN_C const IID IID_IAudioEndpointVolumeCallback = __uuidof(IAudioEndpointVolumeCallback);
#endif

namespace honor {
namespace {

void check(HRESULT hr, const char* action)
{
    if (FAILED(hr)) {
        auto code = ExitCode::failure;
        if (hr == E_ACCESSDENIED) code = ExitCode::access_denied;
        if (hr == REGDB_E_CLASSNOTREG || hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) code = ExitCode::unsupported;
        throw HardwareError(code, std::string(action) + " (HRESULT " +
                            std::to_string(static_cast<std::uint32_t>(hr)) + ")");
    }
}

struct Apartment {
    Apartment() { check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "Initialize audio COM"); }
    ~Apartment() { CoUninitialize(); }
};

template<class T>
struct ComCloser {
    void operator()(T* value) const { value->Release(); }
};
template<class T>
using Com = std::unique_ptr<T, ComCloser<T>>;

struct Registry {
    HKEY key = nullptr;
    Registry(const wchar_t* path, REGSAM access, bool optional = false)
    {
        const auto error = RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, access, &key);
        if (optional && (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)) return;
        verify(error, "Open device settings");
    }
    ~Registry() { if (key) RegCloseKey(key); }
    Registry(const Registry&) = delete;
    static void verify(LSTATUS status, const char* message)
    {
        if (status == ERROR_SUCCESS) return;
        const auto code = status == ERROR_ACCESS_DENIED ? ExitCode::access_denied :
                          status == ERROR_FILE_NOT_FOUND ? ExitCode::unsupported : ExitCode::failure;
        throw HardwareError(code, std::string(message) + " (registry error " + std::to_string(status) + ")");
    }
};

constexpr wchar_t camera_path[] = L"SOFTWARE\\HONOR\\ASvidDMFT\\Settings";
constexpr wchar_t nahimic_path[] =
    L"SOFTWARE\\Nahimic\\NahimicAPO4\\A-Volute.Nahimic\\NahimicSettings\\Applications\\Default";
constexpr wchar_t notify_path[] =
    L"SOFTWARE\\Nahimic\\NahimicAPO4\\A-Volute.Nahimic\\NahimicSettings\\NotificationClients";

std::wstring reg_string(HKEY key, const wchar_t* name)
{
    DWORD bytes = 0;
    Registry::verify(RegGetValueW(key, nullptr, name, RRF_RT_REG_SZ, nullptr, nullptr, &bytes),
                     "Read device setting size");
    std::wstring value(bytes / sizeof(wchar_t), L'\0');
    Registry::verify(RegGetValueW(key, nullptr, name, RRF_RT_REG_SZ, nullptr, value.data(), &bytes),
                     "Read device setting");
    value.resize(std::wcslen(value.c_str()));
    return value;
}

void set_reg_string(HKEY key, const wchar_t* name, const std::wstring& text)
{
    Registry::verify(RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(text.c_str()),
                                  static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t))),
                     "Write device setting");
}

void camera(int wanted)
{
    Registry settings(camera_path, wanted < 0 ? KEY_QUERY_VALUE : KEY_QUERY_VALUE | KEY_SET_VALUE);
    DWORD current = 1;
    DWORD size = sizeof(current);
    const auto state = RegGetValueW(settings.key, nullptr, L"CameraStatus", RRF_RT_REG_DWORD, nullptr, &current, &size);
    if (state != ERROR_FILE_NOT_FOUND) Registry::verify(state, "Read HONOR camera state");
    if (wanted >= 0) {
        const auto value = static_cast<DWORD>(wanted);
        Registry::verify(RegSetValueExW(settings.key, L"CameraStatus", 0, REG_DWORD,
                                       reinterpret_cast<const BYTE*>(&value), sizeof(value)), "Write HONOR camera state");
        Registry::verify(RegGetValueW(settings.key, nullptr, L"CameraStatus", RRF_RT_REG_DWORD,
                                      nullptr, &current, &size), "Verify HONOR camera state");
        if (current != value) throw HardwareError(ExitCode::write_unconfirmed, "Camera state readback differs");
    }
    if (current > 1) throw HardwareError(ExitCode::unsupported, "Unknown HONOR camera state");
    std::cout << (current == 0 ? "off" : "on") << '\n';
}

const std::map<std::string, std::wstring> speaker_profiles{
    {"smart", L"{8AC497F0-3975-4018-A9EF-B08CF31379BD}"},
    {"movie", L"{77F15D11-D6B9-11E7-8F1A-0800200C9A66}"},
    {"music", L"{77F15D10-D6B9-11E7-8F1A-0800200C9A66}"},
    {"game", L"{77F18421-D6B9-11E7-8F1A-0800200C9A66}"},
    {"call", L"{77F18420-D6B9-11E7-8F1A-0800200C9A66}"}
};

void notify_nahimic(HKEY settings)
{
    const auto app = reg_string(settings, L"AppId");
    if (app.empty()) return;
    Registry clients(notify_path, KEY_ENUMERATE_SUB_KEYS, true);
    if (!clients.key) return;
    LARGE_INTEGER stamp{};
    QueryPerformanceCounter(&stamp);
    for (DWORD index = 0;; ++index) {
        wchar_t client[256]{};
        DWORD length = 256;
        if (RegEnumKeyExW(clients.key, index, client, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        const auto path = std::wstring(notify_path) + L"\\" + client + L"\\ApplicationChanged";
        Registry changed(path.c_str(), KEY_SET_VALUE | KEY_QUERY_VALUE, true);
        if (!changed.key) continue;
        auto next = stamp.QuadPart;
        for (DWORD i = 0;; ++i) {
            wchar_t name[64]{};
            DWORD size = 64;
            const auto result = RegEnumValueW(changed.key, i, name, &size, nullptr, nullptr, nullptr, nullptr);
            if (result == ERROR_MORE_DATA) continue;
            if (result != ERROR_SUCCESS) break;
            wchar_t* end = nullptr;
            const auto previous = std::wcstoll(name, &end, 10);
            if (end != name && *end == L'\0' && previous >= next && previous < LLONG_MAX) next = previous + 1;
        }
        set_reg_string(changed.key, std::to_wstring(next).c_str(), app);
    }
}

void speaker(const std::string& wanted = {})
{
    Registry settings(nahimic_path, wanted.empty() ? KEY_QUERY_VALUE : KEY_QUERY_VALUE | KEY_SET_VALUE);
    auto id = reg_string(settings.key, L"ProfileId");
    if (!wanted.empty()) {
        const auto& profile = speaker_profiles.at(wanted);
        set_reg_string(settings.key, L"ProfileId", profile);
        id = reg_string(settings.key, L"ProfileId");
        if (_wcsicmp(id.c_str(), profile.c_str()) != 0) {
            throw HardwareError(ExitCode::write_unconfirmed, "Nahimic profile readback differs");
        }
        try {
            notify_nahimic(settings.key);
        } catch (const HardwareError&) {
            std::cerr << "Nahimic profile was saved; active clients may need to reopen playback.\n";
        }
    }
    for (const auto& [label, profile] : speaker_profiles) {
        if (_wcsicmp(id.c_str(), profile.c_str()) == 0) {
            std::cout << label << '\n';
            return;
        }
    }
    throw HardwareError(ExitCode::unsupported, "Unknown Nahimic speaker profile");
}

Com<IMMDeviceEnumerator> audio_enumerator()
{
    IMMDeviceEnumerator* raw = nullptr;
    check(CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_INPROC_SERVER,
                           IID_IMMDeviceEnumerator, reinterpret_cast<void**>(&raw)), "Open Core Audio");
    return Com<IMMDeviceEnumerator>(raw);
}

Com<IAudioEndpointVolume> default_capture(IMMDeviceEnumerator& enumerator)
{
    IMMDevice* raw_device = nullptr;
    check(enumerator.GetDefaultAudioEndpoint(eCapture, eConsole, &raw_device), "Find default microphone");
    Com<IMMDevice> device(raw_device);
    IAudioEndpointVolume* raw_volume = nullptr;
    check(device->Activate(IID_IAudioEndpointVolume, CLSCTX_INPROC_SERVER, nullptr,
                           reinterpret_cast<void**>(&raw_volume)), "Open microphone volume");
    return Com<IAudioEndpointVolume>(raw_volume);
}

bool muted(IAudioEndpointVolume& endpoint)
{
    BOOL value = FALSE;
    check(endpoint.GetMute(&value), "Read microphone mute state");
    return value != FALSE;
}

void sync_led(bool mute)
{
    HonorWmiSession session;
    session.write(0x0B04 | (mute ? 0x10000U : 0U));
}

void microphone(int wanted)
{
    Apartment apartment;
    const auto enumerator = audio_enumerator();
    const auto endpoint = default_capture(*enumerator);
    if (wanted >= 0) check(endpoint->SetMute(wanted != 0, nullptr), "Set microphone mute");
    const auto actual = muted(*endpoint);
    if (wanted >= 0) {
        if (actual != (wanted != 0)) throw HardwareError(ExitCode::write_unconfirmed, "Microphone mute readback differs");
        try {
            sync_led(actual);
        } catch (const HardwareError& error) {
            throw HardwareError(error.code == ExitCode::access_denied ? ExitCode::access_denied
                                                                      : ExitCode::write_unconfirmed,
                                std::string(actual ? "Microphone muted" : "Microphone unmuted") +
                                    "; LED sync failed: " + error.what());
        }
    }
    std::cout << (actual ? "muted" : "unmuted") << '\n';
}

struct EventCloser {
    void operator()(void* event) const { CloseHandle(event); }
};
using Event = std::unique_ptr<void, EventCloser>;

Event event()
{
    Event value(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!value) throw HardwareError(ExitCode::failure, "Could not create audio notification event");
    return value;
}

class AudioEvents final : public IMMNotificationClient, public IAudioEndpointVolumeCallback {
public:
    Event endpoint_changed = event();
    Event volume_changed = event();

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override
    {
        if (!object) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_IMMNotificationClient) {
            *object = static_cast<IMMNotificationClient*>(this);
        } else if (iid == IID_IAudioEndpointVolumeCallback) {
            *object = static_cast<IAudioEndpointVolumeCallback*>(this);
        } else {
            *object = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const auto remaining = --references_;
        if (!remaining) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA) override
    {
        SetEvent(volume_changed.get());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override
    {
        if (flow == eCapture && role == eConsole) SetEvent(endpoint_changed.get());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    std::atomic<ULONG> references_{1};
};

std::atomic_bool sync_active{false};

void watch_mute(std::stop_token stop, std::promise<void> ready)
{
    try {
        Apartment apartment;
        const auto enumerator = audio_enumerator();
        const Com<AudioEvents> events(new AudioEvents);
        auto endpoint = default_capture(*enumerator);
        const auto stop_event = event();
        std::stop_callback wake(stop, [&] { SetEvent(stop_event.get()); });
        check(enumerator->RegisterEndpointNotificationCallback(events.get()), "Subscribe to default microphone changes");
        struct Registration {
            IMMDeviceEnumerator& enumerator;
            AudioEvents& events;
            Com<IAudioEndpointVolume>& endpoint;
            ~Registration()
            {
                if (endpoint) endpoint->UnregisterControlChangeNotify(&events);
                enumerator.UnregisterEndpointNotificationCallback(&events);
            }
        } registration{*enumerator, *events, endpoint};
        check(endpoint->RegisterControlChangeNotify(events.get()), "Subscribe to microphone mute changes");
        auto last = muted(*endpoint);
        sync_led(last);
        sync_active = true;
        ready.set_value();
        const HANDLE handles[]{stop_event.get(), events->endpoint_changed.get(), events->volume_changed.get()};
        while (!stop.stop_requested()) {
            const auto state = WaitForMultipleObjects(3, handles, FALSE, INFINITE);
            if (state == WAIT_OBJECT_0 || state == WAIT_FAILED) break;
            const auto switched = state == WAIT_OBJECT_0 + 1;
            try {
                if (switched) {
                    if (endpoint) endpoint->UnregisterControlChangeNotify(events.get());
                    endpoint.reset();
                    endpoint = default_capture(*enumerator);
                    check(endpoint->RegisterControlChangeNotify(events.get()), "Subscribe to microphone mute changes");
                }
                if (!endpoint) continue;
                const auto current = muted(*endpoint);
                if (switched || current != last) {
                    sync_led(current);
                    last = current;
                }
            } catch (const HardwareError& error) {
                // Reattempt on the next endpoint or volume event.
                log::write(log::Channel::server, "microphone_led_sync_failed", error.what(),
                           static_cast<long>(error.code));
            } catch (const std::exception& error) {
                log::write(log::Channel::server, "microphone_led_sync_failed", error.what(), 1);
            }
        }
    } catch (const std::exception& error) {
        log::write(log::Channel::server, "microphone_led_sync_failed", error.what(), 1);
        try { ready.set_exception(std::current_exception()); } catch (const std::future_error&) {}
    } catch (...) {
        log::write(log::Channel::server, "microphone_led_sync_failed", "unknown error", 1);
        try { ready.set_exception(std::current_exception()); } catch (const std::future_error&) {}
    }
    sync_active = false;
}

std::jthread audio_sync;

void set_audio_sync(bool enabled, bool background)
{
    if (!background) throw HardwareError(ExitCode::usage, "Continuous microphone LED sync requires the server");
    if (!enabled) {
        stop_audio_sync();
    } else if (!sync_active) {
        stop_audio_sync();
        std::promise<void> ready;
        auto result = ready.get_future();
        audio_sync = std::jthread(watch_mute, std::move(ready));
        try { result.get(); } catch (...) { stop_audio_sync(); throw; }
    }
    std::cout << (enabled ? "on" : "off") << '\n';
    log::write(log::Channel::server, "microphone_led_sync", enabled ? "enabled" : "disabled");
}

struct RealtekService {
    struct Vtable {
        HRESULT (STDMETHODCALLTYPE* query_interface)(RealtekService*, REFIID, void**);
        ULONG (STDMETHODCALLTYPE* add_ref)(RealtekService*);
        ULONG (STDMETHODCALLTYPE* release)(RealtekService*);
        HRESULT (STDMETHODCALLTYPE* get_type_info_count)(RealtekService*, UINT*);
        HRESULT (STDMETHODCALLTYPE* get_type_info)(RealtekService*, UINT, LCID, ITypeInfo**);
        HRESULT (STDMETHODCALLTYPE* get_ids_of_names)(RealtekService*, REFIID, LPOLESTR*, UINT, LCID, DISPID*);
        HRESULT (STDMETHODCALLTYPE* invoke)(RealtekService*, DISPID, REFIID, LCID, WORD,
                                             DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*);
        HRESULT (STDMETHODCALLTYPE* allow_access)(RealtekService*, int);
        HRESULT (STDMETHODCALLTYPE* command)(RealtekService*, const wchar_t*, UINT, int,
                                              void*, UINT, void*, UINT, UINT*);
        HRESULT (STDMETHODCALLTYPE* command_int)(RealtekService*, const wchar_t*, UINT, int, int, int*);
    };
    Vtable* functions;
    void Release() { functions->release(this); }
};

bool has_scene_property(const std::wstring& endpoint)
{
    const auto start = endpoint.rfind(L'{');
    if (start == std::wstring::npos) return false;
    const auto id = endpoint.substr(start);
    GUID guid{};
    if (CLSIDFromString(id.c_str(), &guid) != S_OK) return false;
    const auto path = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\Capture\\" +
                      id + L"\\FxProperties";
    Registry effects(path.c_str(), KEY_ENUMERATE_SUB_KEYS, true);
    if (!effects.key) return false;
    for (DWORD index = 0;; ++index) {
        wchar_t name[256]{};
        DWORD length = 256;
        if (RegEnumKeyExW(effects.key, index, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        if (CLSIDFromString(name, &guid) != S_OK) continue;
        for (const auto* scope : {L"User", L"Default", L"Volatile"}) {
            const auto child = path + L"\\" + name + L"\\" + scope;
            DWORD value = 0, bytes = sizeof(value);
            if (RegGetValueW(HKEY_LOCAL_MACHINE, child.c_str(), L"{16b04f29-43a8-4bf5-81e8-3a2c52be0913},0",
                             RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS) return true;
        }
    }
    return false;
}

void microphone_scene(int requested = 0)
{
    Apartment apartment;
    constexpr GUID clsid{0x615ac66b, 0x72c3, 0x4deb, {0x8f, 0x22, 0x19, 0xb3, 0x72, 0x14, 0x27, 0x87}};
    constexpr GUID iid{0x5ff6484c, 0x1bc1, 0x49e6, {0xb6, 0x1f, 0xa2, 0x07, 0xd6, 0x56, 0xcb, 0xdc}};
    RealtekService* raw = nullptr;
    check(CoCreateInstance(clsid, nullptr, CLSCTX_LOCAL_SERVER, iid, reinterpret_cast<void**>(&raw)),
          "Open Realtek microphone service");
    const Com<RealtekService> service(raw);
    if (service->functions->allow_access(service.get(), 0x9C6BE2) != S_OK) {
        throw HardwareError(ExitCode::access_denied, "Realtek microphone service rejected access");
    }

    const auto enumerator = audio_enumerator();
    IMMDeviceCollection* devices_raw = nullptr;
    check(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &devices_raw), "Enumerate microphones");
    const Com<IMMDeviceCollection> devices(devices_raw);
    UINT count = 0;
    check(devices->GetCount(&count), "Count microphones");
    for (UINT i = 0; i < count; ++i) {
        IMMDevice* device_raw = nullptr;
        check(devices->Item(i, &device_raw), "Open microphone");
        const Com<IMMDevice> device(device_raw);
        wchar_t* id_raw = nullptr;
        check(device->GetId(&id_raw), "Read microphone endpoint ID");
        std::wstring id(id_raw);
        CoTaskMemFree(id_raw);
        if (!has_scene_property(id)) continue;
        int supported = 0, current = 0;
        const auto cmd = [&](UINT code, int index, int value, int& result) {
            return service->functions->command_int(service.get(), id.c_str(), code, index, value, &result) == S_OK;
        };
        if (!cmd(0x10000220, 0, 0, supported) || !supported ||
            !cmd(0x10000222, 0, 0, current) || (current != 2 && current != 3 && current != 19)) continue;
        if (requested) {
            int ignored = 0;
            if (!cmd(0x10000223, 0, requested, ignored)) {
                throw HardwareError(ExitCode::failure, "Realtek microphone service rejected the scene");
            }
            if (!cmd(0x10000222, 0, 0, current) || current != requested) {
                throw HardwareError(ExitCode::write_unconfirmed, "Microphone scene readback differs");
            }
            cmd(requested == 3 ? 0x10000229 : 0x1000022B, 1, 0, ignored);
        }
        std::cout << (current == 2 ? "single" : current == 3 ? "group" : "ambient") << '\n';
        return;
    }
    throw HardwareError(ExitCode::unsupported, "No supported Realtek microphone scene endpoint");
}

}

void stop_audio_sync() noexcept
{
    if (audio_sync.joinable()) {
        audio_sync.request_stop();
        audio_sync.join();
    }
}

bool audio_sync_active() noexcept
{
    return sync_active;
}

void add_audio_commands(CLI::App& app, bool background)
{
    auto* camera_group = app.add_subcommand("camera", "Control the HONOR camera privacy switch");
    camera_group->require_subcommand(1, 1);
    camera_group->add_subcommand("get")->callback([] { camera(-1); });
    choice_command(*camera_group, "set", "Set HONOR camera privacy state", {"on", "off"},
                   [](const auto& value) { camera(value == "on"); });

    auto* audio = app.add_subcommand("audio", "Manage microphone and speaker settings");
    audio->require_subcommand(1, 1);
    auto* mic = audio->add_subcommand("mic", "Manage the default capture endpoint and its HONOR LED");
    mic->require_subcommand(1, 1);
    mic->add_subcommand("get")->callback([] { microphone(-1); });
    choice_command(*mic, "set", "Set Windows capture mute and synchronize the LED", {"muted", "unmuted"},
                   [](const auto& value) { microphone(value == "muted"); });
    choice_command(*mic, "sync", "Subscribe to Windows microphone mute and endpoint change events",
                   {"on", "off"}, [background](const auto& value) { set_audio_sync(value == "on", background); });

    auto* profile = audio->add_subcommand("speaker", "Manage the Nahimic speaker profile");
    profile->require_subcommand(1, 1);
    profile->add_subcommand("get")->callback([] { speaker(); });
    choice_command(*profile, "set", "Set a Nahimic profile", {"smart", "movie", "music", "game", "call"},
                   [](const auto& value) { speaker(value); });

    auto* scene = audio->add_subcommand("pickup", "Manage the Realtek microphone pickup scene");
    scene->require_subcommand(1, 1);
    scene->add_subcommand("get")->callback([] { microphone_scene(); });
    choice_command(*scene, "set", "Set the pickup scene", {"single", "group", "ambient"},
                   [](const auto& value) { microphone_scene(value == "single" ? 2 : value == "group" ? 3 : 19); });
}

}
