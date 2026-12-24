#include "features/battery.hpp"

#include <stdexcept>

// Battery command IDs and response layout are from Honor-PC-Helper.
// See licenses/Honor-PC-Helper.txt.
namespace honor::battery {

bool valid(Thresholds thresholds)
{
    return thresholds.start >= 0 && thresholds.start < thresholds.stop &&
           thresholds.stop <= 100;
}

std::uint64_t write_command(Thresholds thresholds)
{
    if (!valid(thresholds)) {
        throw std::invalid_argument("Expected 0 <= start < stop <= 100");
    }
    return 0x00001003 | (std::uint64_t{static_cast<unsigned>(thresholds.start)} << 16) |
           (std::uint64_t{static_cast<unsigned>(thresholds.stop)} << 24);
}

Thresholds decode(std::span<const std::uint8_t> response)
{
    if (response.size() < 3 || response[1] > 100 || response[2] > 100 ||
        response[1] > response[2]) {
        throw std::runtime_error("Invalid battery threshold response from firmware");
    }
    return {response[1], response[2]};
}

}
