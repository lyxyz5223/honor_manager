#include "hardware/machine_model.hpp"

#include <windows.h>

#include <array>
#include <cwchar>
#include <string_view>

namespace honor {
namespace {

bool bios_property_is(const wchar_t* property, std::wstring_view expected)
{
    constexpr wchar_t path[] = L"HARDWARE\\DESCRIPTION\\System\\BIOS";
    std::array<wchar_t, 128> value{};
    DWORD size = sizeof(value);
    return RegGetValueW(HKEY_LOCAL_MACHINE, path, property, RRF_RT_REG_SZ, nullptr,
                        value.data(), &size) == ERROR_SUCCESS && expected == value.data();
}

bool bios_version_at_least(unsigned expected_major, unsigned expected_minor)
{
    constexpr wchar_t path[] = L"HARDWARE\\DESCRIPTION\\System\\BIOS";
    std::array<wchar_t, 128> value{};
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, path, L"BIOSVersion", RRF_RT_REG_SZ, nullptr,
                     value.data(), &size) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t* end = nullptr;
    const auto major = std::wcstoul(value.data(), &end, 10);
    if (end == value.data() || *end != L'.') return false;
    const auto minor = std::wcstoul(end + 1, &end, 10);
    if (end == value.data() || (*end != L'\0' && *end != L'.')) return false;
    return major > expected_major || (major == expected_major && minor >= expected_minor);
}

}

bool is_dra_c233_supported_bios()
{
    return bios_property_is(L"SystemProductName", L"DRA-XX") &&
           bios_property_is(L"SystemSKU", L"C233") &&
           bios_version_at_least(1, 14);
}

}
