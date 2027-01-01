// coretest's checks of the frame helpers (TeamRun) and what a loop costs its caller.
// Child processes of the same program check what needs a process of its own: few processors, and the end of the process.
#pragma once
#include <windows.h>
#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>
#include "g64core.h"
#include "frameteam.h"

namespace teamtest
{
// cores, logical processors
static_assert(frameteam::PlanHelpers({ 2, 4 }) == 0 && frameteam::PlanHelpers({ 4, 8 }) == 0);
static_assert(frameteam::PlanHelpers({ 6, 12 }) == 2 && frameteam::PlanHelpers({ 6, 6 }) == 1);
static_assert(frameteam::PlanHelpers({ 8, 8 }) == 2 && frameteam::PlanHelpers({ 8, 16 }) == 4);
static_assert(frameteam::PlanHelpers({ 6, 16 }) == 2 && frameteam::PlanHelpers({ 64, 128 }) == frameteam::MostHelpers);

using CheckFn = void (*)(bool ok, const char* what);

inline double NowUs()
{
    static const double perUs = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return double(f.QuadPart) / 1e6; }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return double(now.QuadPart) / perUs;
}

inline void BusyUs(double us) { for (const double end = NowUs() + us; NowUs() < end;) _mm_pause(); }

inline G64TeamStats Read(const G64Core* core) { G64TeamStats stats{}; core->TeamRead(&stats); return stats; }

// Waits until every helper sleeps; false if one does not within two seconds.
inline bool AllAsleep(const G64Core* core)
{
    for (int i = 0; i < 2000; i++, Sleep(1))
        if (const G64TeamStats s = Read(core); s.asleep == s.helpers) return true;
    return false;
}

inline bool HelpersStarted(const G64Core* core)
{
    const int wanted = core->TeamThreads() - 1;
    for (int i = 0; i < 2000 && Read(core).helpers < wanted; i++) Sleep(1);
    return Read(core).helpers == wanted;
}

// One loop that records everything the contract promises.
struct Recorded
{
    std::vector<std::atomic<int>> runs;
    std::atomic<int> entered[16]{}, left[16]{}, inside[16]{};
    std::atomic<int> faults{ 0 };
    uint32_t step;
    int threads;
    double pieceUs;

    Recorded(uint32_t count, uint32_t stepSize, int mostThreads, double us) : runs(count), step(stepSize), threads(mostThreads), pieceUs(us) {}

    G64Loop Loop()
    {
        return { [](void* self, uint32_t from, uint32_t to, int thread) { static_cast<Recorded*>(self)->Piece(from, to, thread); },
                 [](void* self, int thread) { static_cast<Recorded*>(self)->entered[thread & 15]++; },
                 [](void* self, int thread) { static_cast<Recorded*>(self)->left[thread & 15]++; },
                 this, uint32_t(runs.size()), step, threads, -1 };
    }
    void Piece(uint32_t from, uint32_t to, int thread)
    {
        if (thread < 0 || thread >= (std::max)(threads, 1) || to <= from || to > runs.size() || to - from > step || from % step) { faults++; return; }
        if (inside[thread].exchange(1) || entered[thread] != 1 || left[thread]) faults++;
        for (uint32_t i = from; i < to; i++) runs[i]++;
        if (pieceUs > 0) BusyUs(pieceUs);
        inside[thread] = 0;
    }
    // helpers: what TeamRun returned
    bool Right(int helpers) const
    {
        if (faults) return false;
        for (const auto& n : runs) if (n != 1) return false;
        int workers = 0;
        for (int t = 0; t < 16; t++) { if (entered[t] != left[t] || entered[t] > 1) return false; workers += entered[t]; }
        return runs.empty() ? workers == 0 : entered[0] == 1 && workers <= helpers + 1;
    }
};

inline int RunChild(const wchar_t* dll, const wchar_t* mode, int processors)
{
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring line = std::wstring(L"\"") + self + L"\" \"" + dll + L"\" " + mode;
    STARTUPINFOW start{ sizeof start };
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(self, line.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, nullptr, &start, &process)) return -1;
    DWORD_PTR own = 0, present = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &own, &present);
    const DWORD_PTR mask = processors ? own & ((DWORD_PTR(1) << processors) - 1) : own;
    SetProcessAffinityMask(process.hProcess, mask);
    ResumeThread(process.hThread);
    DWORD code = DWORD(-1);
    constexpr DWORD LongestMs = 20000;
    if (WaitForSingleObject(process.hProcess, LongestMs) != WAIT_OBJECT_0) TerminateProcess(process.hProcess, code);
    else GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return int(code);
}

constexpr int ChildPassed = 42;

// The program's own detach at the end of the process, after every other thread is gone: a loop must still run to its end.
inline const G64Core* g_atExit;
inline void NTAPI AtDetach(void*, DWORD reason, void*)
{
    if (reason != DLL_PROCESS_DETACH || !g_atExit) return;
    Recorded loop(64, 1, 4, 0);
    const G64Loop work = loop.Loop();
    const int helpers = g_atExit->TeamRun(&work);
    TerminateProcess(GetCurrentProcess(), helpers == 0 && loop.Right(0) ? ChildPassed : 1);
}

// The process ends while a loop is running on another thread with helpers in it.
inline int ExitChild(const G64Core* core)
{
    HelpersStarted(core);
    std::thread([core] {
        for (;;) { Recorded loop(64, 1, 4, 50); const G64Loop work = loop.Loop(); core->TeamRun(&work); }
    }).detach();
    Sleep(30);
    g_atExit = core;
    ExitProcess(1);
}

// How many threads a loop can have on few processors, and that it runs right there.
inline int FewProcessorsChild(const G64Core* core)
{
    const bool started = HelpersStarted(core);
    for (int i = 0; i < 300; i++)
    {
        Recorded loop(50, 3, 8, i % 10 ? 0 : 20);
        const G64Loop work = loop.Loop();
        if (!loop.Right(core->TeamRun(&work))) return -2;
    }
    return started ? ChildPassed + core->TeamThreads() : -3;
}

// Median and worst tenth of what one call costs the thread that makes it.
struct Cost { double median, p90; };
template <class Before, class Call>
Cost Measure(int rounds, Before&& before, Call&& call)
{
    std::vector<double> us;
    for (int i = 0; i < rounds; i++)
    {
        before();
        const double start = NowUs();
        call();
        us.push_back(NowUs() - start);
    }
    std::sort(us.begin(), us.end());
    return { us[us.size() / 2], us[us.size() * 9 / 10] };
}

inline double ProcessCpuMs()
{
    FILETIME created, ended, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &created, &ended, &kernel, &user);
    const auto ms = [](const FILETIME& t) { return double(uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime) / 1e4; };
    return ms(kernel) + ms(user);
}

inline void PrintCosts(const G64Core* core, const char* where)
{
    const auto empty = [](void*, uint32_t, uint32_t, int) {};
    const auto frame = [core] { core->TeamFrameEnd(); core->TeamFrameBegin(); BusyUs(100); };
    const auto asleep = [core] { core->TeamFrameEnd(); AllAsleep(core); };
    G64Loop four{ empty, nullptr, nullptr, nullptr, 4, 1, 4, -1 };
    core->TeamRun(&four);       // the frames from here on use the team
    printf("    %s, median / p90 us for the caller:\n", where);
    Cost c = Measure(2000, frame, [&] { core->TeamRun(&four); });
    printf("      empty loop of 4 pieces, helpers awake:            %6.2f / %6.2f\n", c.median, c.p90);
    c = Measure(100, asleep, [&] { core->TeamRun(&four); });
    printf("      empty loop of 4 pieces, helpers asleep:           %6.2f / %6.2f\n", c.median, c.p90);
    for (const double totalUs : { 20.0, 50.0, 150.0 })
    {
        const auto piece = [](void* us, uint32_t, uint32_t, int) { BusyUs(*static_cast<double*>(us)); };
        double pieceUs = totalUs / 32;
        G64Loop work{ piece, nullptr, nullptr, &pieceUs, 32, 1, 4, -1 };
        const Cost alone = Measure(200, [] {}, [&] { for (int i = 0; i < 32; i++) piece(&pieceUs, 0, 0, 0); });
        const Cost awake = Measure(300, frame, [&] { core->TeamRun(&work); });
        const Cost sleeping = Measure(100, asleep, [&] { core->TeamRun(&work); });
        struct Shared { const G64Loop* loop; std::atomic<int> next; } shared{ &work, 0 };
        const auto share = [](void* p) { auto& s = *static_cast<Shared*>(p); while (s.next.fetch_add(1) < 32) s.loop->body(s.loop->ctx, 0, 0, 0); };
        const Cost submitted = Measure(100, [] { Sleep(3); }, [&] {
            shared.next = 0;
            G64Counter done{};
            for (int i = 0; i < 3; i++) core->Submit(share, &shared, G64_FRAME, &done);
            share(&shared);
            core->Wait(&done, G64_FRAME);
        });
        printf("      %3.0f us of work: alone %6.1f / %6.1f, awake %6.1f / %6.1f, asleep %6.1f / %6.1f, 3 x Submit %6.1f / %6.1f\n", totalUs,
               alone.median, alone.p90, awake.median, awake.p90, sleeping.median, sleeping.p90, submitted.median, submitted.p90);
    }
    core->TeamFrameEnd();
}

inline void Run(const G64Core* core, const wchar_t* dll, CheckFn check)
{
    Recorded early(1000, 7, 4, 0);
    const G64Loop first = early.Loop();
    check(early.Right(core->TeamRun(&first)), "a loop runs before any helper has started");
    check(HelpersStarted(core), "the helpers start");
    const int threads = core->TeamThreads();
    printf("    %d threads a loop, %s\n", threads, Read(core).haltingWait ? "helpers that are awake halt until a loop is announced" : "helpers that are awake spin");

    // ---- races: loops of every shape, in and out of frames, with helpers awake, falling asleep and sleeping
    std::mt19937 random(1);
    bool right = true;
    for (int i = 0; i < 60000 && right; i++)
    {
        if (i % 16 == 0) core->TeamFrameBegin();
        if (i % 16 == 12) core->TeamFrameEnd();
        if (i % 5000 == 0) core->TeamRest(i % 10000 == 0);
        if (i % 64 == 0) BusyUs(double(random() % 120));        // around the time a helper lingers
        Recorded loop(random() % 40, 1 + random() % 5, 1 + int(random() % 6), random() % 8 ? 0 : double(random() % 4));
        const G64Loop work = loop.Loop();
        right = loop.Right(core->TeamRun(&work));
    }
    core->TeamRest(false);
    check(right, "60000 loops of random shape: every item once, each thread number, enter and leave once");
    G64TeamStats stats = Read(core);
    check(threads == 1 || stats.helped > 0, "helpers took part");
    printf("    %llu loops, %llu with a helper, %llu wakes\n", (unsigned long long)stats.loops, (unsigned long long)stats.helped, (unsigned long long)stats.wakes);

    Recorded huge(0, 1, 4, 0);
    std::atomic<uint64_t> items{ 0 };
    G64Loop wide{ [](void* sum, uint32_t from, uint32_t to, int) { static_cast<std::atomic<uint64_t>*>(sum)->fetch_add(to - from); }, nullptr, nullptr, &items,
                  0xFFFFFFFFu, 0x80000001u, 4, -1 };
    core->TeamRun(&wide);
    check(items == 0xFFFFFFFFu, "the largest count and a step above half of it do not wrap");

    // ---- nested, and from another thread
    struct Nested { const G64Core* core; std::atomic<int> inner{ 0 }, helped{ 0 }; } nested{ core };
    G64Loop outer{ [](void* p, uint32_t, uint32_t, int) {
                      auto& n = *static_cast<Nested*>(p);
                      G64Loop inner{ [](void* q, uint32_t from, uint32_t to, int) { static_cast<Nested*>(q)->inner += int(to - from); }, nullptr, nullptr, p, 10, 2, 4, -1 };
                      n.helped += n.core->TeamRun(&inner);
                  }, nullptr, nullptr, &nested, 200, 1, 4, -1 };
    core->TeamRun(&outer);
    check(nested.inner == 2000 && nested.helped == 0, "a loop inside a loop runs on its own thread");
    std::atomic<bool> stop{ false };
    bool elsewhere = true;
    std::thread other([&] {
        while (!stop) { Recorded loop(20, 3, 4, 0); const G64Loop work = loop.Loop(); const int helpers = core->TeamRun(&work); elsewhere &= helpers == 0 && loop.Right(0); }
    });
    for (int i = 0; i < 5000 && right; i++) { Recorded loop(20, 3, 4, 0); const G64Loop work = loop.Loop(); right = loop.Right(core->TeamRun(&work)); }
    stop = true;
    other.join();
    check(right && elsewhere, "another thread's loops run alone beside those of the game thread");

    // ---- every processor taken: helpers lose theirs in the middle of a loop
    stop = false;
    std::vector<std::thread> hogs;
    for (unsigned i = 0; i < std::thread::hardware_concurrency(); i++) hogs.emplace_back([&] { while (!stop) _mm_pause(); });
    int loaded = 0;
    for (const double end = NowUs() + 1e6; right && NowUs() < end; loaded++)
    {
        Recorded loop(32, 1, 5, 2);
        const G64Loop work = loop.Loop();
        right = loop.Right(core->TeamRun(&work));
    }
    stop = true;
    for (auto& hog : hogs) hog.join();
    check(right, "loops stay right while other threads take every processor");
    printf("    %d loops of 64 us of work in that second\n", loaded);

    // ---- what a helper takes over from the caller, and the profiler
    const unsigned mode = _mm_getcsr();
    _mm_setcsr(mode | 0x6000);                                  // round towards zero
    struct Mode { unsigned wanted; std::atomic<int> wrong{ 0 }; } rounding{ _mm_getcsr() & 0x6000u };
    G64Loop modes{ [](void* p, uint32_t, uint32_t, int) { auto& m = *static_cast<Mode*>(p); if ((_mm_getcsr() & 0x6000u) != m.wanted) m.wrong++; BusyUs(2); },
                   nullptr, nullptr, &rounding, 200, 1, 4, -1 };
    core->TeamRun(&modes);
    _mm_setcsr(mode);
    check(rounding.wrong == 0, "helpers compute with the caller's rounding mode");

    // ---- sleeping
    check(AllAsleep(core), "every helper sleeps once nothing is asked for");
    const double before = ProcessCpuMs();
    Sleep(500);
    check(ProcessCpuMs() - before < 50, "sleeping helpers use no processor time");
    const uint64_t wakes = Read(core).wakes;
    G64Loop tiny{ [](void*, uint32_t, uint32_t, int) {}, nullptr, nullptr, nullptr, 8, 1, 4, -1 };
    check(core->TeamRun(&tiny) == 0 && Read(core).wakes == wakes, "a short loop wakes nobody");
    Recorded longer(64, 1, 4, 20);
    const G64Loop longLoop = longer.Loop();
    const int came = core->TeamRun(&longLoop);
    check(longer.Right(came) && (threads == 1 || came > 0), "a long loop wakes helpers");
    for (int i = 0; i < 10; i++) { core->TeamFrameBegin(); BusyUs(200); }
    check(AllAsleep(core), "frames without a loop keep nobody awake");

    // ---- the worst that waiting awake costs: a loop every 2 ms in frames without a pause
    const double cpuBefore = ProcessCpuMs(), wallBefore = NowUs();
    for (int i = 0; i < 250; i++) { if (i % 5 == 0) { core->TeamFrameEnd(); core->TeamFrameBegin(); } core->TeamRun(&tiny); BusyUs(2000); }
    core->TeamFrameEnd();
    const double busy = (ProcessCpuMs() - cpuBefore) / ((NowUs() - wallBefore) / 1000) - 1;
    printf("    awake through whole frames: Windows counts %.1f logical processors as used besides the caller's\n", busy);

    // ---- processes of their own
    const int one = RunChild(dll, L"few", 1), oneCore = RunChild(dll, L"few", 2);
    check(one == ChildPassed + 1 && oneCore == ChildPassed + 1, "on one processor, and on two, loops run on the caller alone");
    const int all = RunChild(dll, L"few", 0);
    check(all == ChildPassed + threads, "a second process has as many threads a loop as this one");
    const int exit = RunChild(dll, L"exit", 0);
    check(exit == ChildPassed, "the process ends in the middle of a loop, and a loop after that still runs");

    PrintCosts(core, "helpers placed by Windows");
    // as the in-game module does it on a processor with two L3 caches: the caller on the first half
    ULONG bytes = 0;
    GetSystemCpuSetInformation(nullptr, 0, &bytes, GetCurrentProcess(), 0);
    std::vector<unsigned char> buffer(bytes);
    std::vector<ULONG> ids;
    if (GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()), bytes, &bytes, GetCurrentProcess(), 0))
        for (ULONG at = 0; at < bytes; at += reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data() + at)->Size)
            ids.push_back(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data() + at)->CpuSet.Id);
    if (threads == 1) return;
    SetThreadSelectedCpuSets(GetCurrentThread(), ids.data(), ULONG(ids.size() / 2));
    core->TeamPlace();
    PrintCosts(core, "caller on the first half of the processors, helpers on the other");
    SetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0);
    core->TeamPlace();
}
}   // namespace teamtest

#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:g64_team_detach")
#pragma section(".CRT$XLB", long, read)
extern "C" __declspec(allocate(".CRT$XLB")) const PIMAGE_TLS_CALLBACK g64_team_detach = teamtest::AtDetach;
