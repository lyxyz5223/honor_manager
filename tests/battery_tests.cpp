#include "features/battery.hpp"

#include <array>
#include <stdexcept>

using namespace honor::battery;

int main()
{
    if (write_command({40, 70}) != 0x46281003 ||
        !valid({0, 100}) || valid({70, 40}) || valid({50, 50}) ||
        valid({-1, 70}) || valid({40, 101})) {
        return 1;
    }
    const std::array<std::uint8_t, 3> response{0, 40, 70};
    if (decode(response) != Thresholds{40, 70}) {
        return 2;
    }
    try {
        decode(std::span{response}.first(2));
        return 3;
    } catch (const std::runtime_error&) {
        return 0;
    }
}
