// Offline test: the in-game module, loaded into this process, publishes the telemetry block
// (telemetry.h) under the name readers look for, with a valid header.
//   telemetrytest.exe <path to gthruster64-ingame.dll>
#include <windows.h>
#include <cstdio>
#include "telemetry.h"

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: telemetrytest <gthruster64-ingame.dll>\n"); return 2; }
    HMODULE m = LoadLibraryA(argv[1]);
    if (!m) { printf("telemetrytest: FAIL: module not loaded (%lu)\n", GetLastError()); return 1; }
    wchar_t name[64];
    telemetry::BlockName(name, 64, GetCurrentProcessId());
    HANDLE h = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
    int fail = 0;
    auto check = [&](bool ok, const char* what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) fail++; };
    check(h != nullptr, "the module publishes Local\\GThruster64Telemetry.<pid>");
    if (h)
    {
        auto* b = static_cast<const telemetry::Block*>(MapViewOfFile(h, FILE_MAP_READ, 0, 0, sizeof(telemetry::Block)));
        check(b && b->header.magic == telemetry::Magic && b->header.version == telemetry::Version, "header magic and version");
        check(b && b->header.frameCapacity == telemetry::FrameCapacity && b->header.eventCapacity == telemetry::EventCapacity && b->header.qpcFrequency > 0,
              "capacities and clock frequency");
        check(b && b->header.processId == GetCurrentProcessId(), "process id");
        check(b && b->header.frameCount == 0, "no frames before the game runs");
        if (b) UnmapViewOfFile(b);
        CloseHandle(h);
    }
    printf(fail ? "telemetrytest: FAIL (%d)\n" : "telemetrytest: PASS\n", fail);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), fail ? 1 : 0);   // the module waits for lua_shared on its own thread
    return fail ? 1 : 0;
}
