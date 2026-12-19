// What the game thread runs during a map or server load, per load step.
//
// loadscreen.h knows which step was the longest and where it began, not what ran inside it:
// the engine logs a step, then may work for 20 seconds. From the start of a load to its end
// a thread of this module samples the game thread's stack every 5 ms (profiler.h: about 16 us
// suspended per sample, 0.3% of the load). After the load the same thread counts the samples
// of the five longest steps and writes to the log where each one's time went: the path most
// of it was under and the functions it was in. Addresses are module+RVA of the function's start.
#pragma once
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>
#include "profiler.h"

namespace loadprof
{
constexpr int MaxFrames = 64, MaxSamples = 48000, IntervalMs = 5, Steps = 5;   // 48000: 4 minutes
struct Sample { int step, depth; uint64_t pc[MaxFrames]; };                    // pc[0]: where it was
struct Step { double ms; int id; char name[112]; };

enum State : LONG { Idle, Sampling, Reporting };
inline volatile LONG g_state = Idle;
inline volatile LONG g_step;             // the running step's number; the game thread counts it up
inline void (*g_log)(const char* fmt, ...);
inline HANDLE g_wake;
inline DWORD g_tid;
inline Step g_steps[Steps];              // written before Reporting is set
inline Sample* g_samples;
inline int g_count;

struct Names
{
    std::unordered_map<uint64_t, std::string> known;

    // The start of the function pc is in; pc itself where there is no unwind information.
    static uint64_t Start(uint64_t pc)
    {
        // the module may be unloaded while the report is written: guarded reads only
        uint64_t base = 0; RUNTIME_FUNCTION f;
        if (!profiler::FindFunction(pc, base, f)) return pc;
        for (int i = 0; i < 8; i++)                             // a chained part belongs to its function
        {
            const uint64_t at = base + (f.UnwindData & ~DWORD(1));
            uint8_t info[4];
            if (f.UnwindData & 1) { if (!profiler::detail::CopyGuarded(&f, at, sizeof f)) return pc; continue; }
            if (!profiler::detail::CopyGuarded(info, at, sizeof info)) return pc;
            if (!((info[0] >> 3) & UNW_FLAG_CHAININFO)) break;
            if (!profiler::detail::CopyGuarded(&f, at + 4 + ((info[2] + 1) & ~1) * 2, sizeof f)) return pc;
        }
        return base + f.BeginAddress;
    }
    // The name a module exports rva under.
    static bool Export(const uint8_t* base, DWORD rva, char (&out)[61])
    {
        __try
        {
            auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
            auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
            if (!dir.VirtualAddress || !dir.Size) return false;
            auto e = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
            auto fns = reinterpret_cast<const DWORD*>(base + e->AddressOfFunctions), names = reinterpret_cast<const DWORD*>(base + e->AddressOfNames);
            auto ords = reinterpret_cast<const WORD*>(base + e->AddressOfNameOrdinals);
            for (DWORD i = 0; i < e->NumberOfNames; i++)
                if (fns[ords[i]] == rva) { strncpy_s(out, reinterpret_cast<const char*>(base + names[i]), _TRUNCATE); return true; }
            return false;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    static std::string Make(uint64_t fn)
    {
        HMODULE m = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(fn), &m) || !m)
            return "[generated code]";
        char path[MAX_PATH]{};
        GetModuleFileNameA(m, path, MAX_PATH);
        std::string name = strrchr(path, '\\') ? strrchr(path, '\\') + 1 : path;
        if (size_t dot = name.rfind('.'); dot != std::string::npos) name.resize(dot);
        // an exported function has a name
        auto base = reinterpret_cast<const uint8_t*>(m);
        DWORD rva = DWORD(fn - reinterpret_cast<uint64_t>(base));
        char exported[61];
        if (Export(base, rva, exported)) return name + "!" + exported;
        char t[24]; snprintf(t, sizeof t, "+%lX", rva);
        return name + t;
    }
    const std::string& Of(uint64_t fn)
    {
        auto it = known.find(fn);
        return it != known.end() ? it->second : known.emplace(fn, Make(fn)).first->second;
    }
};

// Writes where the time of each step went. Functions, not samples' exact addresses.
inline void Report(const Sample* samples, int count, const Step* steps, void (*log)(const char*, ...))
{
    Names names;
    std::unordered_map<uint64_t, uint64_t> starts;
    auto start = [&](uint64_t pc) { auto it = starts.find(pc); return it != starts.end() ? it->second : starts.emplace(pc, Names::Start(pc)).first->second; };
    for (int s = 0; s < Steps; s++)
    {
        if (steps[s].ms < 250) continue;
        std::vector<const Sample*> in;
        for (int i = 0; i < count; i++) if (samples[i].step == steps[s].id && samples[i].depth > 0) in.push_back(&samples[i]);
        if (in.empty()) { log("load profile: step %d, %.0f ms (%s): no samples", s + 1, steps[s].ms, steps[s].name); continue; }
        const double ms = steps[s].ms / double(in.size());
        log("load profile: step %d, %.0f ms after \"%s\", %zu samples", s + 1, steps[s].ms, steps[s].name, in.size());

        std::unordered_map<uint64_t, int> self, incl;
        std::unordered_map<std::string, int> module;
        for (const Sample* p : in)
        {
            self[start(p->pc[0])]++;
            uint64_t seen[MaxFrames]; int n = 0;
            for (int k = 0; k < p->depth; k++)
            {
                uint64_t f = start(p->pc[k]);
                if (std::find(seen, seen + n, f) == seen + n) { seen[n++] = f; incl[f]++; }
            }
            const std::string& nm = names.Of(start(p->pc[0]));
            module[nm.substr(0, nm.find_first_of("!+"))]++;
        }
        // the path: from the thread's first frame down, always into the largest part, while it
        // holds a quarter of the step. Only the last frames are written.
        std::vector<std::pair<uint64_t, size_t>> path;
        std::vector<const Sample*> at = in;
        for (int d = 0; d < MaxFrames; d++)
        {
            std::unordered_map<uint64_t, int> next;
            for (const Sample* p : at) if (d < p->depth) next[start(p->pc[p->depth - 1 - d])]++;
            uint64_t best = 0; int most = 0;
            for (auto& [f, n] : next) if (n > most) { most = n; best = f; }
            if (!most || size_t(most) * 4 < in.size()) break;
            path.push_back({ best, size_t(most) });
            std::vector<const Sample*> kept;
            for (const Sample* p : at) if (d < p->depth && start(p->pc[p->depth - 1 - d]) == best) kept.push_back(p);
            at.swap(kept);
        }
        for (size_t i = path.size() > 16 ? path.size() - 16 : 0; i < path.size(); i++)
            log("load profile:   path %6.0f ms  %s", double(path[i].second) * ms, names.Of(path[i].first).c_str());
        auto top = [&](auto& counts, size_t n, double below, const char* what, auto name)
        {
            std::vector<std::pair<int, std::string>> v;
            for (auto& [f, c] : counts) if (double(c) < below * double(in.size())) v.push_back({ c, name(f) });
            std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
            std::string line;
            for (size_t i = 0; i < v.size() && i < n && line.size() < 380; i++)
            {
                char t[160]; snprintf(t, sizeof t, "%s%s %.0f", i ? ", " : "", v[i].second.c_str(), v[i].first * ms);
                line += t;
            }
            log("load profile:   %s (ms): %s", what, line.c_str());
        };
        auto fnName = [&](uint64_t f) { return names.Of(f); };
        top(module, 8, 2, "by module", [](const std::string& m) { return m; });
        top(self, 8, 2, "running", fnName);
        top(incl, 14, 0.9, "with what they call", fnName);       // the frames every sample has say nothing
    }
}

inline DWORD WINAPI Thread(LPVOID)
{
    profiler::CopyBuffer buf;
    if (!buf.Init()) return 0;
    for (;;)
    {
        WaitForSingleObject(g_wake, INFINITE);
        profiler::Target t;
        const bool open = t.Open(g_tid);
        while (g_state == Sampling)
        {
            if (open && g_count < MaxSamples)
            {
                Sample& s = g_samples[g_count];
                bool cut = false;
                s.step = g_step;
                int n = profiler::SampleOnce(t, buf, s.pc, MaxFrames, &cut);
                if (n > 0 && s.step == g_step) { s.depth = n; g_count++; }
            }
            Sleep(IntervalMs);
        }
        t.Close();
        Report(g_samples, g_count, g_steps, g_log);
        VirtualFree(g_samples, 0, MEM_RELEASE);
        g_samples = nullptr;
        InterlockedExchange(&g_state, Idle);
    }
}

// Game thread: a load begins. Not while the last one's report is still being written.
inline void Begin()
{
    if (g_state != Idle || !g_log) return;
    if (!g_wake)
    {
        g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        HANDLE h = g_wake ? CreateThread(nullptr, 0, Thread, nullptr, 0, nullptr) : nullptr;
        if (!h) { if (g_wake) CloseHandle(g_wake); g_wake = nullptr; return; }
        CloseHandle(h);
    }
    g_samples = static_cast<Sample*>(VirtualAlloc(nullptr, sizeof(Sample) * MaxSamples, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!g_samples) return;
    g_count = 0;
    g_tid = GetCurrentThreadId();
    InterlockedExchange(&g_state, Sampling);
    SetEvent(g_wake);
}

// Game thread: the load is over; these were its longest steps.
inline void End(const Step (&steps)[Steps])
{
    if (g_state != Sampling) return;
    for (int i = 0; i < Steps; i++) g_steps[i] = steps[i];
    InterlockedExchange(&g_state, Reporting);
}
}
