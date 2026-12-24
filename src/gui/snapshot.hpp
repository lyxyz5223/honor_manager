#pragma once

#include "ipc/local_server.hpp"

namespace honor {
ipc::Reply gui_snapshot(const ipc::Arguments& arguments, const ipc::Dispatch& read_command);
}
