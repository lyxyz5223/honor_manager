#pragma once

#include <optional>

namespace honor {

struct ChargerMonitorStatus {
    const char* monitoring;
    const char* warning;
};

void start_charger_monitor();
void stop_charger_monitor();
ChargerMonitorStatus charger_monitor_status(std::optional<bool> on_ac);

}
