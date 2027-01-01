#include "log.hpp"

#include <windows.h>
#include <shlobj.h>

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>

namespace honor::log {
namespace {

struct Close {
    void operator()(void* handle) const { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, Close>;

struct Free {
    void operator()(wchar_t* text) const { CoTaskMemFree(text); }
};

bool is_reparse_point(const std::filesystem::path& path)
{
    const auto attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

void append(Channel channel, const std::string& line)
{
    PWSTR directory = nullptr;
    const auto result = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &directory);
    const std::unique_ptr<wchar_t, Free> root(directory);
    if (FAILED(result) || !root) return;
    const auto base = std::filesystem::path(root.get()) / L"HonorManager";
    const auto logs = base / L"logs";
    // Elevated processes must not follow user-created junctions or symlinks here.
    if (is_reparse_point(base) || is_reparse_point(logs)) return;
    std::error_code error;
    std::filesystem::create_directories(logs, error);
    if (is_reparse_point(base) || is_reparse_point(logs)) return;
    const auto name = channel == Channel::server ? L"server" : channel == Channel::gui ? L"gui" : L"cli";
    const auto path = logs / (std::wstring(name) + L".log");
    const auto lock_path = logs / (std::wstring(name) + L".lock");
    const auto previous = logs / (std::wstring(name) + L".previous.log");
    if (is_reparse_point(path) || is_reparse_point(lock_path) || is_reparse_point(previous)) return;
    const Handle lock(CreateFileW(lock_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    OVERLAPPED region{};
    if (lock.get() == INVALID_HANDLE_VALUE ||
        !LockFileEx(lock.get(), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &region)) return;

    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    constexpr DWORD limit = 1024 * 1024;
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes) &&
        (attributes.nFileSizeHigh || attributes.nFileSizeLow + line.size() > limit)) {
        if (is_reparse_point(path) || is_reparse_point(previous) ||
            !MoveFileExW(path.c_str(), previous.c_str(), MOVEFILE_REPLACE_EXISTING)) return;
    }
    const Handle file(CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                  nullptr, OPEN_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (file.get() == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(file.get(), line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
}

}

void write(Channel channel, std::string_view event, std::string_view detail, long code) noexcept
{
    try {
        SYSTEMTIME now{};
        GetSystemTime(&now);
        char stamp[48]{};
        std::snprintf(stamp, sizeof(stamp), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
                      unsigned(now.wYear), unsigned(now.wMonth), unsigned(now.wDay),
                      unsigned(now.wHour), unsigned(now.wMinute), unsigned(now.wSecond),
                      unsigned(now.wMilliseconds));
        auto line = std::string(stamp) + " pid=" + std::to_string(GetCurrentProcessId()) +
                    " event=" + std::string(event) + " code=" + std::to_string(code);
        if (!detail.empty()) {
            line += " detail=";
            for (const auto character : detail.substr(0, 1024)) {
                line += static_cast<unsigned char>(character) < 32 ? ' ' : character;
            }
        }
        append(channel, line + "\r\n");
    } catch (...) {
        // Diagnostics must not affect hardware operations or process startup.
    }
}

}
