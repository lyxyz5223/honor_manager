#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace honor {

class ColorLut {
public:
    explicit ColorLut(std::uint32_t internal_target);
    ~ColorLut();

    void apply(const std::wstring& source_profile);
    void restore();
    std::optional<bool> matches_applied();

private:
    struct Session;
    std::unique_ptr<Session> session_;
};

}
