#include "hardware/honor_wmi.hpp"

#include <windows.h>
#include <wbemidl.h>
#include <oleauto.h>

#include <array>
#include <atomic>
#include <cwchar>
#include <memory>
#include <sstream>
#include <string_view>

namespace honor {
namespace {

constexpr long timeout_ms = 20'000;

void check(HRESULT result, const char* operation)
{
    if (result == WBEM_S_TIMEDOUT) {
        throw HardwareError(ExitCode::failure, std::string(operation) + " timed out");
    }
    if (SUCCEEDED(result)) {
        return;
    }
    if (result == E_ACCESSDENIED || result == static_cast<HRESULT>(WBEM_E_ACCESS_DENIED)) {
        throw HardwareError(ExitCode::access_denied,
                            std::string(operation) + ": access denied. Retry in an elevated terminal.");
    }

    const auto code = result == static_cast<HRESULT>(WBEM_E_INVALID_CLASS) ||
                              result == static_cast<HRESULT>(WBEM_E_INVALID_NAMESPACE) ||
                              result == static_cast<HRESULT>(WBEM_E_INVALID_METHOD)
                          ? ExitCode::unsupported : ExitCode::failure;
    std::ostringstream message;
    message << operation << " failed (HRESULT 0x" << std::hex
            << static_cast<std::uint32_t>(result) << ')';
    throw HardwareError(code, message.str());
}

class ComApartment {
public:
    ComApartment() { check(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "Initialize COM"); }
    ~ComApartment() { CoUninitialize(); }
};

template<class T>
struct ComPtr {
    T* value = nullptr;

    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ~ComPtr() { reset(); }
    void reset()
    {
        if (value) {
            value->Release();
            value = nullptr;
        }
    }
    T* operator->() const
    {
        if (!value) throw HardwareError(ExitCode::failure, "WMI returned no interface object");
        return value;
    }
};

struct Bstr {
    explicit Bstr(const wchar_t* text) : value(SysAllocString(text))
    {
        if (!value) throw std::bad_alloc();
    }
    Bstr(const Bstr&) = delete;
    ~Bstr() { SysFreeString(value); }
    BSTR value;
};

struct Variant : VARIANT {
    Variant() { VariantInit(this); }
    Variant(const Variant&) = delete;
    ~Variant() { VariantClear(this); }
};

std::wstring string_property(IWbemClassObject* object, const wchar_t* name)
{
    if (!object) throw HardwareError(ExitCode::failure, "WMI returned no instance object");
    Variant property;
    check(object->Get(name, 0, &property, nullptr, nullptr), "Read WMI instance property");
    return property.vt == VT_BSTR && property.bstrVal ? property.bstrVal : L"";
}

struct WmiRoot {
    ComApartment apartment;
    ComPtr<IWbemServices> services;

    WmiRoot()
    {
        const auto security = CoInitializeSecurity(nullptr, -1, nullptr, nullptr,
                                                   RPC_C_AUTHN_LEVEL_DEFAULT,
                                                   RPC_C_IMP_LEVEL_IMPERSONATE, nullptr,
                                                   EOAC_NONE, nullptr);
        if (security != RPC_E_TOO_LATE) {
            check(security, "Initialize COM security");
        }
        ComPtr<IWbemLocator> locator;
        check(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                               IID_IWbemLocator, reinterpret_cast<void**>(&locator.value)),
              "Create WMI locator");
        check(locator->ConnectServer(Bstr(L"ROOT\\WMI").value, nullptr, nullptr, nullptr,
                                     WBEM_FLAG_CONNECT_USE_MAX_WAIT, nullptr, nullptr,
                                     &services.value), "Connect to ROOT\\WMI");
        check(CoSetProxyBlanket(services.value, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE,
                                nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE,
                                nullptr, EOAC_NONE), "Configure WMI authentication");
    }
};

struct CallbackCompletion {
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~CallbackCompletion() { if (event) CloseHandle(event); }
};

class OemEventSink final : public IWbemObjectSink {
public:
    OemEventSink(std::function<void(std::uint16_t)> event, std::function<void()> end,
                 std::shared_ptr<CallbackCompletion> completion)
        : on_event_(std::move(event)), on_end_(std::move(end)), completion_(std::move(completion)) {}
    ~OemEventSink()
    {
        if (completion_ && completion_->event) SetEvent(completion_->event);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override
    {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid != IID_IUnknown && iid != IID_IWbemObjectSink) return E_NOINTERFACE;
        *object = static_cast<IWbemObjectSink*>(this);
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

    HRESULT STDMETHODCALLTYPE Indicate(LONG count, IWbemClassObject** objects) override
    {
        try {
            for (LONG index = 0; index < count; ++index) {
                Variant value;
                if (!objects[index] || FAILED(objects[index]->Get(L"Force", 0, &value, nullptr, nullptr))) continue;
                if (value.vt == VT_I4 || value.vt == VT_UI4) {
                    on_event_(static_cast<std::uint16_t>(value.ulVal & 0xffff));
                }
            }
            return S_OK;
        } catch (...) {
            return E_FAIL;
        }
    }

    HRESULT STDMETHODCALLTYPE SetStatus(LONG flags, HRESULT, BSTR, IWbemClassObject*) override
    {
        try {
            if (flags == WBEM_STATUS_COMPLETE) on_end_();
            return S_OK;
        } catch (...) {
            return E_FAIL;
        }
    }

private:
    std::atomic<ULONG> references_{1};
    std::function<void(std::uint16_t)> on_event_;
    std::function<void()> on_end_;
    std::shared_ptr<CallbackCompletion> completion_;
};

void find_single(WmiRoot& root, const wchar_t* query, ComPtr<IWbemClassObject>& result)
{
    ComPtr<IEnumWbemClassObject> entries;
    check(root.services->ExecQuery(Bstr(L"WQL").value, Bstr(query).value,
                                   WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                   nullptr, &entries.value), "Query monitor brightness");
    ULONG count = 0;
    check(entries->Next(timeout_ms, 1, &result.value, &count), "Read monitor brightness device");
    if (!count) throw HardwareError(ExitCode::unsupported, "No active brightness control interface");
    ComPtr<IWbemClassObject> extra;
    check(entries->Next(timeout_ms, 1, &extra.value, &count), "Check monitor brightness device");
    if (count) throw HardwareError(ExitCode::unsupported, "Multiple active WMI brightness devices");
}

unsigned read_brightness(WmiRoot& root)
{
    ComPtr<IWbemClassObject> monitor;
    find_single(root, L"SELECT * FROM WmiMonitorBrightness WHERE Active=True", monitor);
    Variant current;
    check(monitor->Get(L"CurrentBrightness", 0, &current, nullptr, nullptr), "Read brightness");
    if (current.vt != VT_UI1 || current.bVal > 100) {
        throw HardwareError(ExitCode::failure, "Unexpected WMI brightness value");
    }
    return current.bVal;
}

}

struct HonorWmiEvents::Connection : WmiRoot {
    std::shared_ptr<CallbackCompletion> completion_ = std::make_shared<CallbackCompletion>();
    ComPtr<IWbemObjectSink> sink;
    ComPtr<IWbemObjectSink> stub;
    ComPtr<IWbemUnsecuredApartment> apartment;

    Connection(std::function<void(std::uint16_t)> on_event, std::function<void()> on_end)
    {
        sink.value = new OemEventSink(std::move(on_event), std::move(on_end), completion_);
        check(CoCreateInstance(CLSID_UnsecuredApartment, nullptr, CLSCTX_LOCAL_SERVER,
                               IID_IWbemUnsecuredApartment, reinterpret_cast<void**>(&apartment.value)),
              "Open WMI callback apartment");
        check(apartment->CreateSinkStub(sink.value, WBEM_FLAG_UNSECAPP_CHECK_ACCESS, nullptr, &stub.value),
              "Create authenticated WMI event callback");
        check(services->ExecNotificationQueryAsync(Bstr(L"WQL").value,
              Bstr(L"SELECT * FROM OemWMIEvent").value, 0, nullptr, stub.value),
              "Subscribe to HONOR firmware events");
    }

    ~Connection()
    {
        if (stub.value) services->CancelAsyncCall(stub.value);
        stub.reset();
        apartment.reset();
        sink.reset();
        // Wait briefly for in-flight callbacks and the callback apartment to release the sink.
        if (completion_ && completion_->event) WaitForSingleObject(completion_->event, 3000);
    }
};

HonorWmiEvents::HonorWmiEvents(std::function<void(std::uint16_t)> on_event, std::function<void()> on_end)
    : connection_(std::make_unique<Connection>(std::move(on_event), std::move(on_end))) {}

HonorWmiEvents::~HonorWmiEvents() = default;

unsigned monitor_brightness(int requested)
{
    if (requested > 100) throw HardwareError(ExitCode::usage, "Brightness must be between 0 and 100");
    WmiRoot root;
    if (requested < 0) return read_brightness(root);
    const auto before = read_brightness(root);
    if (before == static_cast<unsigned>(requested)) return before;
    ComPtr<IWbemClassObject> monitor;
    find_single(root, L"SELECT * FROM WmiMonitorBrightnessMethods WHERE Active=True", monitor);
    ComPtr<IWbemClassObject> type;
    check(root.services->GetObject(Bstr(L"WmiMonitorBrightnessMethods").value, 0, nullptr,
                                   &type.value, nullptr), "Read WMI brightness class");
    ComPtr<IWbemClassObject> signature;
    check(type->GetMethod(L"WmiSetBrightness", 0, &signature.value, nullptr), "Read brightness method");
    ComPtr<IWbemClassObject> input;
    check(signature->SpawnInstance(0, &input.value), "Create brightness input");
    Variant brightness;
    brightness.vt = VT_UI1;
    brightness.bVal = static_cast<BYTE>(requested);
    Variant timeout;
    timeout.vt = VT_I4;
    timeout.lVal = 0;
    check(input->Put(L"Brightness", 0, &brightness, 0), "Set brightness input");
    check(input->Put(L"Timeout", 0, &timeout, 0), "Set brightness timeout");
    const auto path = string_property(monitor.value, L"__PATH");
    ComPtr<IWbemCallResult> pending;
    check(root.services->ExecMethod(Bstr(path.c_str()).value, Bstr(L"WmiSetBrightness").value,
                                    WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, input.value,
                                    nullptr, &pending.value), "Set monitor brightness");
    ComPtr<IWbemClassObject> output;
    check(pending->GetResultObject(timeout_ms, &output.value), "Wait for monitor brightness");
    if (!output.value) {
        // Some providers apply the change without returning a method output object.
        const auto actual = read_brightness(root);
        if (actual == static_cast<unsigned>(requested)) return actual;
        throw HardwareError(ExitCode::write_unconfirmed, "Brightness method returned no result; current brightness is " +
                            std::to_string(actual) + "%");
    }
    Variant status;
    check(output->Get(L"ReturnValue", 0, &status, nullptr, nullptr), "Read brightness return code");
    if ((status.vt != VT_I4 && status.vt != VT_UI4) || status.ulVal != 0) {
        throw HardwareError(ExitCode::failure, "Monitor rejected the brightness setting");
    }
    return read_brightness(root);
}

struct HonorWmiSession::Connection : WmiRoot {
    ComPtr<IWbemClassObject> input_definition;
    std::wstring instance_path;

    Connection()
    {
        // Match the instance preference used by Honor-PC-Helper.
        ComPtr<IEnumWbemClassObject> instances;
        check(services->ExecQuery(Bstr(L"WQL").value, Bstr(L"SELECT * FROM OemWMIMethod").value,
                                  WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                  nullptr, &instances.value), "Query Honor WMI instances");
        for (;;) {
            ComPtr<IWbemClassObject> instance;
            ULONG count = 0;
            check(instances->Next(timeout_ms, 1, &instance.value, &count), "Enumerate Honor WMI instances");
            if (count == 0) break;
            const auto name = string_property(instance.value, L"InstanceName");
            constexpr std::wstring_view preferred_suffix = L"HWMI_0";
            const bool preferred = name.size() >= preferred_suffix.size() &&
                _wcsicmp(name.c_str() + name.size() - preferred_suffix.size(), preferred_suffix.data()) == 0;
            if (preferred || instance_path.empty()) {
                instance_path = string_property(instance.value, L"__PATH");
            }
            if (preferred && !instance_path.empty()) break;
        }
        if (instance_path.empty()) {
            throw HardwareError(ExitCode::unsupported, "Honor OemWMIMethod instance not found");
        }
        ComPtr<IWbemClassObject> wmi_class;
        check(services->GetObject(Bstr(L"OemWMIMethod").value, 0, nullptr, &wmi_class.value,
                                  nullptr), "Read Honor WMI class");
        check(wmi_class->GetMethod(L"OemWMIfun", 0, &input_definition.value, nullptr),
              "Read Honor WMI method signature");
    }
};

HonorWmiSession::HonorWmiSession() : connection_(std::make_unique<Connection>()) {}
HonorWmiSession::~HonorWmiSession() = default;

std::vector<std::uint8_t> HonorWmiSession::call(std::uint64_t command)
{
    // Match the 64-byte payload and little-endian command used by Honor-PC-Helper.
    std::array<std::uint8_t, 64> bytes{};
    for (unsigned index = 0; index < sizeof(command); ++index) {
        bytes[index] = static_cast<std::uint8_t>(command >> (8 * index));
    }
    Variant payload;
    payload.vt = VT_ARRAY | VT_UI1;
    payload.parray = SafeArrayCreateVector(VT_UI1, 0, static_cast<ULONG>(bytes.size()));
    if (!payload.parray) throw std::bad_alloc();
    for (long index = 0; index < static_cast<long>(bytes.size()); ++index) {
        check(SafeArrayPutElement(payload.parray, &index, &bytes[index]), "Encode WMI input");
    }

    ComPtr<IWbemClassObject> input;
    check(connection_->input_definition->SpawnInstance(0, &input.value), "Create WMI input");
    check(input->Put(L"u8Input", 0, &payload, 0), "Set WMI input");
    ComPtr<IWbemCallResult> call_result;
    check(connection_->services->ExecMethod(Bstr(connection_->instance_path.c_str()).value,
                                           Bstr(L"OemWMIfun").value, WBEM_FLAG_RETURN_IMMEDIATELY,
                                           nullptr, input.value, nullptr, &call_result.value),
          "Invoke Honor WMI method");
    ComPtr<IWbemClassObject> output;
    check(call_result->GetResultObject(timeout_ms, &output.value), "Wait for Honor WMI response");
    if (!output.value) throw HardwareError(ExitCode::failure, "Honor WMI returned no method result");

    Variant response;
    check(output->Get(L"u8Output", 0, &response, nullptr, nullptr), "Read WMI output");
    if (response.vt != (VT_ARRAY | VT_UI1) || !response.parray ||
        SafeArrayGetDim(response.parray) != 1) {
        throw HardwareError(ExitCode::failure, "Invalid Honor WMI output type");
    }
    long first = 0;
    long last = 0;
    check(SafeArrayGetLBound(response.parray, 1, &first), "Read WMI output bounds");
    check(SafeArrayGetUBound(response.parray, 1, &last), "Read WMI output bounds");
    const auto size = static_cast<std::int64_t>(last) - first + 1;
    if (size <= 0) {
        throw HardwareError(ExitCode::failure, "Empty Honor WMI response");
    }
    std::vector<std::uint8_t> result(static_cast<std::size_t>(size));
    for (std::size_t offset = 0; offset < result.size(); ++offset) {
        auto index = static_cast<long>(first + static_cast<std::int64_t>(offset));
        check(SafeArrayGetElement(response.parray, &index, &result[offset]), "Decode WMI output");
    }
    if (result.front() != 0) {
        throw FirmwareError(result.front());
    }
    return result;
}

void HonorWmiSession::write(std::uint64_t command)
{
    try {
        call(command);
    } catch (const HardwareError& error) {
        if (error.code != ExitCode::failure) throw;
        throw HardwareError(ExitCode::write_unconfirmed,
                            std::string("Write could not be confirmed: ") + error.what());
    }
}

}
