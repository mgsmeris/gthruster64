// One log per start of the game: the log of the start before moves to gthruster64-dll.1.log, that one to .2, and so on.
#pragma once
#include <windows.h>
#include <string>

namespace logrotate
{
constexpr int KeptLogs = 10;        // the running one included

inline std::wstring Older(const std::wstring& log, int age)
{
    const size_t dot = log.find_last_of(L'.');
    return log.substr(0, dot) + L"." + std::to_wstring(age) + log.substr(dot);
}

// Before the first line of this start is written. When the log is in use by another process it stays and is appended to.
inline void Rotate(const std::wstring& log)
{
    if (GetFileAttributesW(log.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    const std::wstring first = Older(log, 1), aside = log + L".tmp";
    if (!MoveFileExW(log.c_str(), aside.c_str(), MOVEFILE_REPLACE_EXISTING)) return;
    for (int age = KeptLogs - 2; age >= 1; age--) MoveFileExW(Older(log, age).c_str(), Older(log, age + 1).c_str(), MOVEFILE_REPLACE_EXISTING);
    MoveFileExW(aside.c_str(), first.c_str(), MOVEFILE_REPLACE_EXISTING);
}

// Once per process, however many copies of the module it loads. A child process has another id and is a start of its own.
inline void RotateOnce(const std::wstring& log)
{
    constexpr wchar_t Variable[] = L"GTHRUSTER64_LOG_OF_PROCESS";
    wchar_t seen[16] = L"";
    const std::wstring self = std::to_wstring(GetCurrentProcessId());
    if (GetEnvironmentVariableW(Variable, seen, ARRAYSIZE(seen)) && self == seen) return;
    SetEnvironmentVariableW(Variable, self.c_str());
    Rotate(log);
}
}
