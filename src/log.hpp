#pragma once

#include <string_view>

namespace honor::log {

enum class Channel { server, gui, cli };

void write(Channel channel, std::string_view event, std::string_view detail = {}, long code = 0) noexcept;

}
