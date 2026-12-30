#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace honor::ipc {

using Fields = std::vector<std::pair<std::string, std::string>>;

struct Reply {
    int code = 0;
    std::string output;
    std::string error;
    Fields fields;

    Reply() = default;
    Reply(int status, std::string out, std::string err, Fields data = {})
        : code(status), output(std::move(out)), error(std::move(err)), fields(std::move(data)) {}
};

using Arguments = std::vector<std::string>;
using Dispatch = std::function<Reply(const Arguments&)>;

Reply request(const Arguments& arguments, unsigned reply_timeout_ms = 180'000);
Reply stop_if_running();
void serve(const Dispatch& dispatch, const std::function<void()>& on_stop);
Reply start();
Reply start_sibling_server();
Reply elevate_server(std::wstring executable = {});
bool elevated();
void prepare_elevated_server(const std::string& expected_endpoint);

}
