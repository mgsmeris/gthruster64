#include "report.h"

#include <cstdarg>
#include <cstdio>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace g64fs {
namespace {

using WarningFn = void (*)(const char* format, ...);

WarningFn findTier0Warning() {
    const HMODULE tier0 = GetModuleHandleA("tier0.dll");
    return tier0 ? reinterpret_cast<WarningFn>(GetProcAddress(tier0, "Warning")) : nullptr;
}

}   // namespace

void report(const char* format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);

    OutputDebugStringA(line);
    if (const WarningFn warning = findTier0Warning())
        warning("%s", line);
    else
        fputs(line, stderr);
}

}   // namespace g64fs
