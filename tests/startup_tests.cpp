#include "gui/startup_task.hpp"

#include <iostream>
#include <string>

namespace {

int failures = 0;

void expect(bool condition, const char* name)
{
    if (!condition) {
        std::cerr << "FAIL: " << name << '\n';
        ++failures;
    }
}

}

int main()
{
    const std::wstring backend = L"C:\\Program Files\\A&B\\honormanager.exe";
    const std::wstring sid = L"S-1-5-21-1-2-3-1001";
    const auto xml = honor::startup::scheduled_task_xml(backend, sid);
    expect(xml.find(L"<Command>C:\\Program Files\\A&amp;B\\honormanager.exe</Command>") != std::wstring::npos,
           "backend command is escaped");
    expect(xml.find(L"<Arguments>server run --scheduled</Arguments>") != std::wstring::npos,
           "scheduled arguments present");
    expect(xml.find(L"<WorkingDirectory>C:\\Program Files\\A&amp;B\\</WorkingDirectory>") != std::wstring::npos,
           "working directory is escaped");
    expect(xml.find(L"<RunLevel>HighestAvailable</RunLevel>") != std::wstring::npos,
           "run level is highest available");
    expect(xml.find(L"<UserId>" + sid + L"</UserId>") != std::wstring::npos,
           "account SID is present");

    if (failures) {
        std::cerr << failures << " startup test(s) failed\n";
        return 1;
    }
    std::cout << "startup tests passed\n";
    return 0;
}
