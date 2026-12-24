#pragma once

#include <cstdint>
#include <span>

namespace honor::battery {

struct Thresholds {
    int start;
    int stop;

    bool operator==(const Thresholds&) const = default;
};

constexpr std::uint64_t read_command = 0x00001103;

bool valid(Thresholds thresholds);
std::uint64_t write_command(Thresholds thresholds);
Thresholds decode(std::span<const std::uint8_t> response);

}
