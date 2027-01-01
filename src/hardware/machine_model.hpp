#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace honor {
struct MachineIdentity {
    std::wstring product;
    std::wstring sku;
    std::wstring bios;
};

MachineIdentity machine_identity();
bool is_dra_c233_supported_bios();

inline bool bios_version_at_least(std::wstring_view version, unsigned expected_major,
                                  unsigned expected_minor)
{
    const auto parse = [&](std::size_t& position, unsigned& value) {
        const auto start = position;
        unsigned result = 0;
        while (position < version.size() && version[position] >= L'0' && version[position] <= L'9') {
            if (result > 100000) return false;
            result = result * 10 + static_cast<unsigned>(version[position] - L'0');
            ++position;
        }
        if (position == start) return false;
        value = result;
        return true;
    };
    std::size_t position = 0;
    unsigned major = 0;
    unsigned minor = 0;
    if (!parse(position, major)) return false;
    if (position >= version.size() || version[position] != L'.') return false;
    ++position;
    if (!parse(position, minor)) return false;
    if (position < version.size() && version[position] != L'.') return false;
    return major > expected_major || (major == expected_major && minor >= expected_minor);
}
}
