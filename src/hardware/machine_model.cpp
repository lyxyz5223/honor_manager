#include "hardware/machine_model.hpp"

#include <windows.h>

#include <array>
#include <cwchar>
#include <string_view>

namespace honor {
namespace {

std::wstring bios_property_value(const wchar_t* property)
{
    constexpr wchar_t path[] = L"HARDWARE\\DESCRIPTION\\System\\BIOS";
    std::array<wchar_t, 128> value{};
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, path, property, RRF_RT_REG_SZ, nullptr,
                     value.data(), &size) != ERROR_SUCCESS) {
        return {};
    }
    return value.data();
}

bool bios_property_is(const wchar_t* property, std::wstring_view expected)
{
    return expected == bios_property_value(property);
}

bool bios_version_supported()
{
    constexpr wchar_t path[] = L"HARDWARE\\DESCRIPTION\\System\\BIOS";
    std::array<wchar_t, 128> value{};
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, path, L"BIOSVersion", RRF_RT_REG_SZ, nullptr,
                     value.data(), &size) != ERROR_SUCCESS) {
        return false;
    }
    return bios_version_at_least(value.data(), 1, 14);
}

}

bool is_dra_c233_supported_bios()
{
    return bios_property_is(L"SystemProductName", L"DRA-XX") &&
           bios_property_is(L"SystemSKU", L"C233") &&
           bios_version_supported();
}

MachineIdentity machine_identity()
{
    return {bios_property_value(L"SystemProductName"), bios_property_value(L"SystemSKU"),
            bios_property_value(L"BIOSVersion")};
}

}
