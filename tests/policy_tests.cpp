#include "features/firmware_settings.hpp"
#include "hardware/machine_model.hpp"

#include <iostream>
#include <optional>

namespace {

int failures = 0;

void expect(bool condition, const char* name)
{
    if (!condition) {
        std::cerr << "FAIL: " << name << '\n';
        ++failures;
    }
}

}

int main()
{
    using honor::bios_version_at_least;
    expect(bios_version_at_least(L"1.14", 1, 14), "1.14 accepted");
    expect(bios_version_at_least(L"1.15", 1, 14), "1.15 accepted");
    expect(bios_version_at_least(L"1.14.1", 1, 14), "1.14.1 accepted");
    expect(bios_version_at_least(L"2.0", 1, 14), "2.0 accepted");
    expect(!bios_version_at_least(L"1.13", 1, 14), "1.13 rejected");
    expect(!bios_version_at_least(L"0.99", 1, 14), "0.99 rejected");
    expect(!bios_version_at_least(L"", 1, 14), "empty rejected");
    expect(!bios_version_at_least(L"1", 1, 14), "missing minor rejected");
    expect(!bios_version_at_least(L"1.", 1, 14), "empty minor rejected");
    expect(!bios_version_at_least(L"1.15a", 1, 14), "suffix rejected");
    expect(!bios_version_at_least(L"garbage", 1, 14), "garbage rejected");

    using honor::performance_power_ready;
    expect(performance_power_ready(true, 20), "AC and 20% ready");
    expect(performance_power_ready(true, 100), "AC and 100% ready");
    expect(!performance_power_ready(true, 19), "below 20% rejected");
    expect(!performance_power_ready(true, std::nullopt), "unknown charge rejected");
    expect(!performance_power_ready(false, 100), "battery power rejected");
    expect(!performance_power_ready(std::nullopt, 100), "unknown AC state rejected");

    if (failures) {
        std::cerr << failures << " policy test(s) failed\n";
        return 1;
    }
    std::cout << "policy tests passed\n";
    return 0;
}
