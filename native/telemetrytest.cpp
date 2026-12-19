// Offline test: the in-game module, loaded into this process, publishes the telemetry block
// (telemetry.h) under the name readers look for, with a valid header.
//   telemetrytest.exe <path to gthruster64-ingame.dll>
#include <windows.h>
#include <cstdio>
#include "telemetry.h"
#include "profiler.h"
#include <string>

// In a process of its own (the switches are read once): loads the module next to an options
// file and returns which of the three switches answer "on", as bits; 64 when it cannot ask.
static int AskSwitches(const char* dll)
{
    HMODULE m = LoadLibraryA(dll);
    auto ask = m ? reinterpret_cast<double (*)(const char*, int*)>(GetProcAddress(m, "GtOptionLookupNs")) : nullptr;
    int bits = ask ? 0 : 64, on = 0;
    if (ask)
    {
        ask("light_cache", &on);  bits |= on ? 1 : 0;     // =1 in the file
        ask("disp_shadows", &on); bits |= on ? 2 : 0;     // =0 in the file
        ask("trace_results", &on); bits |= on ? 4 : 0;    // not in the file
    }
    TerminateProcess(GetCurrentProcess(), bits);
    return bits;
}
static int RunAskSwitches(const std::string& dll, const char* safe)
{
    char self[MAX_PATH]; GetModuleFileNameA(nullptr, self, MAX_PATH);
    std::string cmd = "\"" + std::string(self) + "\" --switches \"" + dll + "\"";
    SetEnvironmentVariableA("GTHRUSTER64_SAFE_MODE", safe);
    STARTUPINFOA si{ sizeof si }; PROCESS_INFORMATION pi{};
    DWORD code = 128;
    if (CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
    {
        if (WaitForSingleObject(pi.hProcess, 30000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 129);
        WaitForSingleObject(pi.hProcess, 5000);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
    SetEnvironmentVariableA("GTHRUSTER64_SAFE_MODE", nullptr);
    return int(code);
}

int main(int argc, char** argv)
{
    if (argc > 2 && !strcmp(argv[1], "--switches")) return AskSwitches(argv[2]);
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
    {
        // the profiler's block and wake event, with its sampler waiting (no samples until asked)
        wchar_t pn[64];
        profiler::BlockName(pn, 64, GetCurrentProcessId());
        HANDLE ph = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, pn);
        auto* pb = ph ? static_cast<const profiler::Block*>(MapViewOfFile(ph, FILE_MAP_READ, 0, 0, sizeof(profiler::Block))) : nullptr;
        check(pb && pb->header.magic == profiler::Magic && pb->header.version == profiler::Version && pb->header.processId == GetCurrentProcessId(),
              "the module publishes Local\\GThruster64Profile.<pid> (read-write for the companion)");
        check(pb && pb->header.active == 0 && pb->header.sampleCount == 0, "the profiler is idle until the companion asks");
        profiler::WakeName(pn, 64, GetCurrentProcessId());
        HANDLE pe = OpenEventW(EVENT_MODIFY_STATE, FALSE, pn);
        check(pe != nullptr, "the profiler's wake event");
        if (pe) CloseHandle(pe);
        if (pb) UnmapViewOfFile(pb);
        if (ph) CloseHandle(ph);
    }
    {
        // feature switches are read from gthruster-options.txt once and answered from memory:
        // they are asked for on every Lua call (a file read there cost ~15 ms per frame)
        using Fn = double (*)(const char*, int*);
        auto cost = reinterpret_cast<Fn>(GetProcAddress(m, "GtOptionLookupNs"));
        int on = -1;
        double ns = cost ? cost("diag_jit", &on) : -1;
        char d[96]; snprintf(d, sizeof d, "feature switch lookup: %.1f ns per call (diag_jit=%d)", ns, on);
        check(cost && ns >= 0 && ns < 1000.0, d);
    }
    {
        // a switch is on only when the file says 1; safe mode (an untested game build) turns all off
        char t[MAX_PATH]; GetTempPathA(MAX_PATH, t);
        std::string dir = std::string(t) + "gthruster64-switches-" + std::to_string(GetCurrentProcessId()), dll = dir + "\\gthruster64-ingame.dll";
        CreateDirectoryA(dir.c_str(), nullptr);
        bool ready = CopyFileA(argv[1], dll.c_str(), FALSE) != 0;
        FILE* f = nullptr;
        if (!fopen_s(&f, (dir + "\\gthruster-options.txt").c_str(), "w") && f) { fputs("light_cache=1\ndisp_shadows=0\n", f); fclose(f); }
        int normal = ready ? RunAskSwitches(dll, nullptr) : -1, safe = ready ? RunAskSwitches(dll, "1") : -1;
        char d[128]; snprintf(d, sizeof d, "only a switch set to 1 is on; 0 and missing are off (answers %d)", normal);
        check(normal == 1, d);
        snprintf(d, sizeof d, "safe mode: every switch is off (answers %d)", safe);
        check(safe == 0, d);
        WIN32_FIND_DATAA fd; HANDLE h2 = FindFirstFileA((dir + "\\*").c_str(), &fd);
        if (h2 != INVALID_HANDLE_VALUE)
        {
            do if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileA((dir + "\\" + fd.cFileName).c_str()); while (FindNextFileA(h2, &fd));
            FindClose(h2);
        }
        RemoveDirectoryA(dir.c_str());
    }
    printf(fail ? "telemetrytest: FAIL (%d)\n" : "telemetrytest: PASS\n", fail);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), fail ? 1 : 0);   // the module waits for lua_shared on its own thread
    return fail ? 1 : 0;
}
