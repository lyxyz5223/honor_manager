#include "gui/startup_task.hpp"
#include "ipc/local_server.hpp"

#include <aclapi.h>
#include <shellapi.h>
#include <sddl.h>
#include <taskschd.h>

#include <memory>
#include <set>
#include <string>
#include <vector>

namespace honor::startup {
namespace {

struct Close {
    void operator()(void* handle) const { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, Close>;

template<class T>
struct Release {
    void operator()(T* object) const { object->Release(); }
};

HRESULT win_error() { return HRESULT_FROM_WIN32(GetLastError()); }

std::wstring module_path()
{
    std::wstring path(32768, L'\0');
    const auto size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!size || size >= path.size()) return {};
    path.resize(size);
    return path;
}

std::wstring account_sid()
{
    HANDLE raw = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) return {};
    const Handle token(raw);
    DWORD size = 0;
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
    if (!size) return {};
    std::vector<BYTE> buffer(size);
    if (!GetTokenInformation(token.get(), TokenUser, buffer.data(), size, &size)) return {};
    LPWSTR sid = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &sid)) return {};
    const std::wstring result(sid);
    LocalFree(sid);
    return result;
}

std::wstring sibling_backend(const std::wstring& gui)
{
    const auto separator = gui.find_last_of(L'\\');
    if (separator == std::wstring::npos) return {};
    const auto backend = gui.substr(0, separator + 1) + L"honormanager.exe";
    const auto attributes = GetFileAttributesW(backend.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) return {};
    return backend;
}

bool directory_writable_by_user(const std::wstring& directory)
{
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR raw_descriptor = nullptr;
    if (GetNamedSecurityInfoW(directory.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                              nullptr, nullptr, &dacl, nullptr, &raw_descriptor) != ERROR_SUCCESS) {
        return true;
    }
    const std::unique_ptr<void, decltype(&LocalFree)> descriptor(raw_descriptor, &LocalFree);
    if (!dacl) return true;
    const std::set<std::wstring> principals{account_sid(), L"S-1-5-11", L"S-1-5-32-545", L"S-1-1-0"};
    ACL_SIZE_INFORMATION size{};
    if (!GetAclInformation(dacl, &size, sizeof(size), AclSizeInformation)) return true;
    constexpr DWORD write_access = FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE | WRITE_DAC |
                                   GENERIC_WRITE | GENERIC_ALL;
    for (DWORD index = 0; index < size.AceCount; ++index) {
        void* raw_ace = nullptr;
        if (!GetAce(dacl, index, &raw_ace)) continue;
        const auto* header = static_cast<const ACE_HEADER*>(raw_ace);
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) continue;
        const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw_ace);
        LPWSTR raw_sid = nullptr;
        if (!ConvertSidToStringSidW(const_cast<PSID>(reinterpret_cast<const void*>(&ace->SidStart)), &raw_sid)) continue;
        const std::wstring sid(raw_sid);
        LocalFree(raw_sid);
        if (principals.count(sid) && (ace->Mask & write_access)) return true;
    }
    return false;
}

struct Bstr {
    BSTR value;
    explicit Bstr(const std::wstring& text) : value(SysAllocString(text.c_str())) {}
    ~Bstr() { SysFreeString(value); }
    operator BSTR() const { return value; }
};

std::wstring xml_escape(std::wstring_view text)
{
    std::wstring escaped;
    for (const auto ch : text) {
        if (ch == L'&') escaped += L"&amp;";
        else if (ch == L'<') escaped += L"&lt;";
        else if (ch == L'>') escaped += L"&gt;";
        else escaped += ch;
    }
    return escaped;
}

std::wstring task_xml(const std::wstring& backend, const std::wstring& sid)
{
    return L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">"
           L"<RegistrationInfo><Description>Start the Honor Manager local backend at sign-in.</Description>"
           L"</RegistrationInfo><Triggers><LogonTrigger><Enabled>true</Enabled><UserId>" + sid +
           L"</UserId></LogonTrigger></Triggers><Principals><Principal id=\"Owner\"><UserId>" + sid +
           L"</UserId><LogonType>InteractiveToken</LogonType><RunLevel>HighestAvailable</RunLevel></Principal>"
           L"</Principals><Settings><MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>"
           L"<DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>"
           L"<StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>"
           L"<AllowStartOnDemand>true</AllowStartOnDemand><StartWhenAvailable>false</StartWhenAvailable>"
           L"<RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable><RunOnlyIfIdle>false</RunOnlyIfIdle>"
           L"<WakeToRun>false</WakeToRun><ExecutionTimeLimit>PT0S</ExecutionTimeLimit></Settings>"
           L"<Actions Context=\"Owner\"><Exec><Command>" + xml_escape(backend) +
           L"</Command><Arguments>server run --scheduled</Arguments><WorkingDirectory>" +
           xml_escape(std::wstring_view(backend).substr(0, backend.find_last_of(L'\\') + 1)) +
           L"</WorkingDirectory></Exec></Actions></Task>";
}

enum class Operation { query, add, remove };

HRESULT task(Operation operation, const std::wstring& sid, const std::wstring& backend = {})
{
    if (sid.empty()) return E_ACCESSDENIED;
    const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE) return initialized;
    struct Apartment {
        HRESULT result;
        ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    } apartment{initialized};
    ITaskService* raw_service = nullptr;
    auto result = CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_ITaskService, reinterpret_cast<void**>(&raw_service));
    if (FAILED(result)) return result;
    const std::unique_ptr<ITaskService, Release<ITaskService>> service(raw_service);
    const VARIANT empty{};
    result = service->Connect(empty, empty, empty, empty);
    if (FAILED(result)) return result;
    ITaskFolder* raw_folder = nullptr;
    result = service->GetFolder(Bstr(L"\\"), &raw_folder);
    if (FAILED(result)) return result;
    const std::unique_ptr<ITaskFolder, Release<ITaskFolder>> folder(raw_folder);
    const Bstr name(L"HonorManager-" + sid);
    if (operation == Operation::remove) {
        result = folder->DeleteTask(name, 0);
        return result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ? S_OK : result;
    }
    IRegisteredTask* registered = nullptr;
    if (operation == Operation::query) {
        result = folder->GetTask(name, &registered);
    } else {
        const Bstr xml(task_xml(backend, sid));
        const Bstr account(sid);
        VARIANT user{};
        user.vt = VT_BSTR;
        user.bstrVal = account.value;
        result = folder->RegisterTask(name, xml, TASK_CREATE_OR_UPDATE, user, empty,
                                      TASK_LOGON_INTERACTIVE_TOKEN, empty, &registered);
        if (SUCCEEDED(result) && !registered) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
    }
    if (registered) registered->Release();
    return result;
}

}

HRESULT task_status() { return task(Operation::query, account_sid()); }

HRESULT configure_task(bool enabled)
{
    const auto sid = account_sid();
    if (sid.empty()) return E_ACCESSDENIED;
    if (!enabled) {
        if (task(Operation::query, sid) == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) return S_OK;
        const auto result = task(Operation::remove, sid);
        if (result != E_ACCESSDENIED) return result;
    }
    const auto gui = module_path();
    if (gui.empty()) return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
    if (honor::ipc::elevated()) return run_task_helper(enabled, sid);

    const auto args = std::wstring(enabled ? L"--add-startup-task " : L"--remove-startup-task ") + sid;
    SHELLEXECUTEINFOW launch{};
    launch.cbSize = sizeof(launch);
    launch.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    launch.lpVerb = L"runas";
    launch.lpFile = gui.c_str();
    launch.lpParameters = args.c_str();
    launch.nShow = SW_HIDE;
    const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const auto launched = ShellExecuteExW(&launch);
    const auto error = launched ? S_OK : win_error();
    if (SUCCEEDED(initialized)) CoUninitialize();
    if (!launched) return error;
    const Handle process(launch.hProcess);
    if (!process || WaitForSingleObject(process.get(), INFINITE) != WAIT_OBJECT_0) return E_FAIL;
    DWORD exit_code = 0;
    if (!GetExitCodeProcess(process.get(), &exit_code)) return win_error();
    return static_cast<HRESULT>(exit_code);
}

int run_task_helper(bool enabled, std::wstring_view expected_sid)
{
    const auto sid = account_sid();
    if (sid.empty() || sid != expected_sid) return HRESULT_FROM_WIN32(ERROR_INVALID_OWNER);
    if (!honor::ipc::elevated()) return E_ACCESSDENIED;
    if (!enabled) return task(Operation::remove, sid);
    const auto backend = sibling_backend(module_path());
    if (backend.empty()) return HRESULT_FROM_WIN32(ERROR_INSTALL_SOURCE_ABSENT);
    const auto directory = backend.substr(0, backend.find_last_of(L'\\'));
    if (directory_writable_by_user(directory)) return HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
    return task(Operation::add, sid, backend);
}

int run_scheduled_backend()
{
    // Older registered tasks still use the GUI as their entry point.
    if (!honor::ipc::elevated()) return E_ACCESSDENIED;
    const auto gui = module_path();
    const auto backend = sibling_backend(gui);
    if (backend.empty()) return HRESULT_FROM_WIN32(ERROR_INSTALL_SOURCE_ABSENT);
    const auto directory = backend.substr(0, backend.find_last_of(L'\\'));
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    auto args = L"\"" + backend + L"\" server run";
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(backend.c_str(), args.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, directory.c_str(), &startup, &child)) return win_error();
    const Handle process(child.hProcess), thread(child.hThread);
    if (WaitForSingleObject(process.get(), INFINITE) != WAIT_OBJECT_0) return win_error();
    DWORD code = 0;
    if (!GetExitCodeProcess(process.get(), &code)) return win_error();
    return static_cast<int>(code);
}

std::wstring scheduled_task_xml(const std::wstring& backend, const std::wstring& sid)
{
    return task_xml(backend, sid);
}

}
