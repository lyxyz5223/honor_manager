#pragma once

#include <windows.h>

#include <string>
#include <string_view>

namespace honor::startup {

HRESULT task_status();
HRESULT configure_task(bool enabled);
int run_task_helper(bool enabled, std::wstring_view expected_sid);
int run_scheduled_backend();
std::wstring scheduled_task_xml(const std::wstring& backend, const std::wstring& sid);

}
