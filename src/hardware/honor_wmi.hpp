#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace honor {

unsigned monitor_brightness(int requested = -1);

enum class ExitCode {
    success = 0,
    failure = 1,
    usage = 2,
    access_denied = 3,
    unsupported = 4,
    firmware_rejected = 5,
    write_unconfirmed = 6
};

struct HardwareError : std::runtime_error {
    HardwareError(ExitCode code, const std::string& message)
        : std::runtime_error(message), code(code) {}

    ExitCode code;
};

struct FirmwareError : HardwareError {
    explicit FirmwareError(std::uint8_t status)
        : HardwareError(ExitCode::firmware_rejected,
                        "Firmware rejected command (status " + std::to_string(status) + ")"),
          status(status) {}

    std::uint8_t status;
};

class HonorWmiSession {
public:
    HonorWmiSession();
    ~HonorWmiSession();

    HonorWmiSession(const HonorWmiSession&) = delete;
    HonorWmiSession& operator=(const HonorWmiSession&) = delete;

    std::vector<std::uint8_t> call(std::uint64_t command);
    void write(std::uint64_t command);

private:
    struct Connection;
    std::unique_ptr<Connection> connection_;
};

class HonorWmiEvents {
public:
    HonorWmiEvents(std::function<void(std::uint16_t)> on_event, std::function<void()> on_end);
    ~HonorWmiEvents();

private:
    struct Connection;
    std::unique_ptr<Connection> connection_;
};

}
