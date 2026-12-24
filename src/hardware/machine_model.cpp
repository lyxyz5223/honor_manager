#include "hardware/machine_model.hpp"

#include <windows.h>

#include <array>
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

}

bool is_dra_c233_bios_114()
{
    return bios_property_is(L"SystemProductName", L"DRA-XX") &&
           bios_property_is(L"SystemSKU", L"C233") &&
           bios_property_is(L"BIOSVersion", L"1.14");
}

}
