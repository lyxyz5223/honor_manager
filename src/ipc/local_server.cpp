#include "ipc/local_server.hpp"
#include "log.hpp"

#include <windows.h>
#include <objbase.h>
#include <sddl.h>
#include <shellapi.h>

#include <array>
#include <algorithm>
#include <charconv>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace honor::ipc {
namespace {

constexpr DWORD capacity = 16 * 1024;
constexpr DWORD io_timeout = 3'000;
constexpr std::string_view protocol = "HM1";

struct HandleCloser {
    void operator()(void* handle) const { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, HandleCloser>;

struct LocalDeleter {
    void operator()(void* memory) const { LocalFree(memory); }
};

[[noreturn]] void fail(const char* operation, DWORD error = GetLastError())
{
    throw std::runtime_error(std::string(operation) + " (Windows error " +
                             std::to_string(error) + ")");
}

struct Endpoint {
    std::wstring name;
    std::wstring sid;
    DWORD session = 0;
};

Endpoint endpoint()
{
    HANDLE raw_token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) fail("Open process token");
    Handle token(raw_token);
    DWORD size = 0;
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
    if (size == 0) fail("Query user token size");
    std::vector<unsigned char> buffer(size);
    if (!GetTokenInformation(token.get(), TokenUser, buffer.data(), size, &size)) {
        fail("Read user token");
    }
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
    wchar_t* raw_sid = nullptr;
    if (!ConvertSidToStringSidW(user->User.Sid, &raw_sid)) fail("Read user SID");
    std::unique_ptr<wchar_t, LocalDeleter> sid(raw_sid);
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) fail("Read session ID");
    return {L"\\\\.\\pipe\\honormanager-v1-" + std::wstring(sid.get()) + L"-" +
                std::to_wstring(session), sid.get(), session};
}

bool client_matches(HANDLE pipe, const Endpoint& local)
{
    ULONG pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &pid) || pid == 0) return false;
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process.get()) return false;
    HANDLE raw_token = nullptr;
    if (!OpenProcessToken(process.get(), TOKEN_QUERY, &raw_token)) return false;
    Handle token(raw_token);
    DWORD size = 0;
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
    if (size == 0) return false;
    std::vector<unsigned char> buffer(size);
    if (!GetTokenInformation(token.get(), TokenUser, buffer.data(), size, &size)) return false;
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
    wchar_t* raw_sid = nullptr;
    if (!ConvertSidToStringSidW(user->User.Sid, &raw_sid)) return false;
    std::unique_ptr<wchar_t, LocalDeleter> sid(raw_sid);
    if (local.sid != sid.get()) return false;
    DWORD session = 0;
    DWORD session_size = sizeof(session);
    if (!GetTokenInformation(token.get(), TokenSessionId, &session, sizeof(session), &session_size)) return false;
    return session == local.session;
}

std::wstring executable_path(bool sibling)
{
    std::wstring executable(32768, L'\0');
    const auto size = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (size == 0 || size == executable.size()) fail("Find server executable");
    executable.resize(size);
    if (sibling) {
        executable.erase(executable.find_last_of(L"\\/") + 1);
        executable += L"honormanager.exe";
    }
    return executable;
}

class Operation {
public:
    Operation() : event_(CreateEventW(nullptr, TRUE, FALSE, nullptr))
    {
        if (!event_) fail("Create pipe event");
        state.hEvent = event_.get();
    }

    DWORD wait(HANDLE pipe, DWORD timeout, const char* name)
    {
        const auto result = WaitForSingleObject(event_.get(), timeout);
        if (result != WAIT_OBJECT_0) {
            const auto error = result == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
            CancelIoEx(pipe, &state);
            DWORD ignored = 0;
            GetOverlappedResult(pipe, &state, &ignored, TRUE);
            fail(name, error);
        }
        DWORD bytes = 0;
        if (!GetOverlappedResult(pipe, &state, &bytes, FALSE)) fail(name);
        return bytes;
    }

    OVERLAPPED state{};

private:
    Handle event_;
};

void send(HANDLE pipe, const std::string& message, DWORD timeout)
{
    if (message.empty() || message.size() > capacity) {
        throw std::runtime_error("Pipe message exceeds the protocol limit");
    }
    Operation operation;
    DWORD written = 0;
    const auto size = static_cast<DWORD>(message.size());
    if (!WriteFile(pipe, message.data(), size, &written, &operation.state)) {
        if (GetLastError() != ERROR_IO_PENDING) fail("Write pipe message");
        written = operation.wait(pipe, timeout, "Write pipe message");
    }
    if (written != size) throw std::runtime_error("Incomplete pipe message");
}

bool token_elevated()
{
    HANDLE raw = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) fail("Open process token");
    Handle token(raw);
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    if (!GetTokenInformation(token.get(), TokenElevation, &elevation, sizeof(elevation), &size)) {
        fail("Read token elevation");
    }
    return elevation.TokenIsElevated != 0;
}

std::string receive(HANDLE pipe, DWORD timeout)
{
    std::array<char, capacity> buffer;
    Operation operation;
    DWORD read = 0;
    if (!ReadFile(pipe, buffer.data(), capacity, &read, &operation.state)) {
        if (GetLastError() != ERROR_IO_PENDING) fail("Read pipe message");
        read = operation.wait(pipe, timeout, "Read pipe message");
    }
    return {buffer.data(), read};
}

std::string pack(const Arguments& fields)
{
    std::string message;
    for (const auto& field : fields) {
        message.append(field);
        message.push_back('\0');
    }
    return message;
}

Arguments unpack(std::string_view message)
{
    Arguments fields;
    while (!message.empty()) {
        const auto end = message.find('\0');
        if (end == std::string_view::npos || fields.size() == 512) {
            throw std::runtime_error("Invalid pipe message");
        }
        fields.emplace_back(message.substr(0, end));
        message.remove_prefix(end + 1);
    }
    if (fields.empty() || fields.front() != protocol) {
        throw std::runtime_error("Incompatible pipe protocol");
    }
    fields.erase(fields.begin());
    return fields;
}

struct ServerNotRunning : std::runtime_error {
    ServerNotRunning() : std::runtime_error("Server is not running. Run honormanager server start or use --direct.") {}
};

Handle connect(const std::wstring& name, DWORD timeout)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto raw = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                     OPEN_EXISTING, FILE_FLAG_OVERLAPPED |
                                         SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (raw != INVALID_HANDLE_VALUE) {
            Handle pipe(raw);
            DWORD mode = PIPE_READMODE_MESSAGE;
            if (!SetNamedPipeHandleState(pipe.get(), &mode, nullptr, nullptr)) fail("Set pipe read mode");
            return pipe;
        }
        const auto error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) {
            throw ServerNotRunning{};
        }
        if (error != ERROR_PIPE_BUSY) fail("Connect to server", error);
        if (!WaitNamedPipeW(name.c_str(), timeout)) {
            const auto wait_error = GetLastError();
            if (wait_error == ERROR_FILE_NOT_FOUND) throw ServerNotRunning{};
            fail("Connect to server", wait_error);
        }
    }
    throw std::runtime_error("Server is busy");
}

}

bool elevated() { return token_elevated(); }

Reply request(const Arguments& arguments, unsigned reply_timeout_ms)
{
    Arguments fields{std::string(protocol)};
    fields.insert(fields.end(), arguments.begin(), arguments.end());
    const auto started = GetTickCount64();
    const auto remaining = [&]() -> DWORD {
        const auto elapsed = GetTickCount64() - started;
        return elapsed >= reply_timeout_ms ? 1u : static_cast<DWORD>(reply_timeout_ms - elapsed);
    };
    // A busy server holds the only pipe instance while a command runs, so the
    // connection wait shares the caller's reply timeout instead of a fixed 3 s.
    auto pipe = connect(endpoint().name, remaining());
    send(pipe.get(), pack(fields), std::min<DWORD>(io_timeout, remaining()));
    const auto reply = unpack(receive(pipe.get(), remaining()));
    send(pipe.get(), "ack", std::min<DWORD>(io_timeout, remaining()));
    int code = 0;
    if (reply.size() < 3 || (reply.size() - 3) % 2) throw std::runtime_error("Invalid server reply");
    const auto& raw = reply[0];
    const auto parsed = std::from_chars(raw.data(), raw.data() + raw.size(), code);
    if (parsed.ec != std::errc{} || parsed.ptr != raw.data() + raw.size() || code < 0 || code > 255) {
        throw std::runtime_error("Invalid server exit code");
    }
    Fields data;
    for (std::size_t i = 3; i < reply.size(); i += 2) data.emplace_back(reply[i], reply[i + 1]);
    return {code, reply[1], reply[2], std::move(data)};
}

Reply stop_if_running()
{
    try {
        return request({"server", "stop"});
    } catch (const ServerNotRunning&) {
        return {0, "server=not_running\n", {}};
    }
}

void serve(const Dispatch& dispatch, const std::function<void()>& on_stop)
{
    const auto local = endpoint();
    PSECURITY_DESCRIPTOR raw_security = nullptr;
    const auto sddl = L"D:P(A;;GA;;;" + local.sid + L")S:(ML;;NW;;;ME)";
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                               &raw_security, nullptr)) {
        fail("Create pipe access rules");
    }
    std::unique_ptr<void, LocalDeleter> security(raw_security);
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), security.get(), FALSE};
    const auto raw = CreateNamedPipeW(local.name.c_str(),
                                      PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
                                          FILE_FLAG_FIRST_PIPE_INSTANCE,
                                      PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_REJECT_REMOTE_CLIENTS,
                                      1, capacity, capacity, 0, &attributes);
    if (raw == INVALID_HANDLE_VALUE) fail("Create local server pipe");
    Handle pipe(raw);
    log::write(log::Channel::server, "ready");
    bool stop = false;
    while (!stop) {
        Operation operation;
        if (!ConnectNamedPipe(pipe.get(), &operation.state)) {
            const auto error = GetLastError();
            if (error == ERROR_IO_PENDING) {
                operation.wait(pipe.get(), INFINITE, "Accept pipe connection");
            } else if (error == ERROR_NO_DATA) {
                DisconnectNamedPipe(pipe.get());
                continue;
            } else if (error != ERROR_PIPE_CONNECTED) {
                fail("Accept pipe connection", error);
            }
        }

        try {
            if (!client_matches(pipe.get(), local)) {
                log::write(log::Channel::server, "client_rejected", "account or session mismatch",
                           ERROR_ACCESS_DENIED);
                DisconnectNamedPipe(pipe.get());
                continue;
            }
            Reply reply;
            try {
                const auto args = unpack(receive(pipe.get(), io_timeout));
                if (args == Arguments{"server", "status"}) {
                    reply = {0, "server=running pid=" + std::to_string(GetCurrentProcessId()) + "\n", {}};
                } else if (args == Arguments{"server", "privilege"}) {
                    reply = {0, elevated() ? "administrator" : "standard", {}};
                } else if (args == Arguments{"server", "stop"}) {
                    stop = true;
                    std::string warning;
                    try {
                        on_stop();
                    } catch (const std::exception& error) {
                        log::write(log::Channel::server, "cleanup_failed", error.what(), 1);
                        warning = std::string("Cleanup failed: ") + error.what() + '\n';
                    } catch (...) {
                        log::write(log::Channel::server, "cleanup_failed", "unknown error", 1);
                        warning = "Cleanup failed: unknown error\n";
                    }
                    reply = {0, "server=stopped\n", std::move(warning)};
                } else {
                    reply = dispatch(args);
                }
            } catch (const std::exception& error) {
                log::write(log::Channel::server, "request_failed", error.what(), 1);
                reply = {1, {}, std::string(error.what()) + '\n'};
            }
            Arguments fields{std::string(protocol), std::to_string(reply.code), reply.output, reply.error};
            for (const auto& [key, value] : reply.fields) {
                fields.push_back(key);
                fields.push_back(value);
            }
            auto message = pack(fields);
            if (message.size() > capacity) {
                log::write(log::Channel::server, "reply_too_large", {}, 1);
                fields = {std::string(protocol), "1", {},
                          "Server reply exceeds the pipe protocol limit\n"};
                message = pack(fields);
            }
            send(pipe.get(), message, io_timeout);
            // Wait for the caller to consume the reply before disconnecting the pipe.
            receive(pipe.get(), io_timeout);
        } catch (const std::exception& error) {
            // A timed-out or disconnected client must not stop the server.
            log::write(log::Channel::server, "connection_failed", error.what(), 1);
        }
        DisconnectNamedPipe(pipe.get());
    }
}

static Reply start_process(bool sibling)
{
    try {
        return request({"server", "status"});
    } catch (const ServerNotRunning&) {
        // The first pipe instance flag arbitrates concurrent starts.
    }
    const auto executable = executable_path(sibling);
    auto command = L"\"" + executable + L"\" server run";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
        fail("Start background server");
    }
    Handle child(process.hProcess);
    Handle thread(process.hThread);
    for (int attempt = 0; attempt < 30; ++attempt) {
        if (WaitForSingleObject(child.get(), 100) == WAIT_OBJECT_0) break;
        try {
            return request({"server", "status"}, 500);
        } catch (const std::exception&) {
            // The process may still be creating the pipe.
        }
    }
    return request({"server", "status"});
}

Reply start() { return start_process(false); }
Reply start_sibling_server() { return start_process(true); }

void prepare_elevated_server(const std::string& expected_endpoint)
{
    const auto name = endpoint().name;
    if (!elevated() || std::wstring(expected_endpoint.begin(), expected_endpoint.end()) != name) {
        throw std::runtime_error("Elevation requires the same Windows account and session");
    }
    if (!WaitNamedPipeW(name.c_str(), io_timeout) && GetLastError() == ERROR_FILE_NOT_FOUND) return;

    const auto current = request({"server", "privilege"});
    if (current.code != 0 && request({"server", "status"}).code != 0) {
        throw std::runtime_error("Could not verify the current server");
    }
    if (current.output == "administrator") throw std::runtime_error("An elevated server is already running");
    const auto stopped = request({"server", "stop"});
    if (stopped.code != 0) throw std::runtime_error(stopped.error);
    for (unsigned attempt = 0; attempt < 40; ++attempt) {
        if (!WaitNamedPipeW(name.c_str(), 10) && GetLastError() == ERROR_FILE_NOT_FOUND) return;
        Sleep(25);
    }
    throw std::runtime_error("Previous server did not release its pipe");
}

Reply elevate_server(std::wstring executable)
{
    try {
        const auto current = request({"server", "privilege"});
        if (current.code == 0 && current.output == "administrator") return current;
    } catch (const std::runtime_error&) {}

    if (executable.empty()) executable = executable_path(true);
    const auto parameters = L"server upgrade \"" + endpoint().name + L"\"";
    SHELLEXECUTEINFOW launch{};
    launch.cbSize = sizeof(launch);
    launch.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    launch.lpVerb = L"runas";
    launch.lpFile = executable.c_str();
    launch.lpParameters = parameters.c_str();
    launch.nShow = SW_HIDE;
    const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const auto launched = ShellExecuteExW(&launch);
    const auto launch_error = launched ? ERROR_SUCCESS : GetLastError();
    if (SUCCEEDED(initialized)) CoUninitialize();
    if (!launched) {
        if (launch_error == ERROR_CANCELLED) return {3, {}, "uac_cancelled"};
        fail("Request UAC elevation", launch_error);
    }
    Handle process(launch.hProcess);
    for (unsigned attempt = 0; attempt < 60; ++attempt) {
        if (process && WaitForSingleObject(process.get(), 150) == WAIT_OBJECT_0) break;
        try {
            const auto current = request({"server", "privilege"});
            if (current.code == 0 && current.output == "administrator") return current;
        } catch (const std::runtime_error&) {}
    }
    return {3, {}, "Elevated server did not start. Use the same Windows account and an up-to-date server executable."};
}

}
