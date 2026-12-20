// The render thread's stage timers (draw, commit, pass, textures, recording, pipelines, present, GPU wait): the CPU's
// timestamp counter instead of QueryPerformanceCounter. A draw is timed at about eight points; measured on the render
// thread of a city map, the QueryPerformanceCounter calls alone took 4 % of it. The counter is read with one
// instruction.
//
// The counter runs at a fixed rate on every core when the CPU says so (invariant TSC, CPUID 0x80000007 EDX bit 8); its
// rate is learned against QueryPerformanceCounter from the first reading in the process to the latest one, so it needs
// no wait and becomes exact within seconds. A CPU without an invariant counter keeps QueryPerformanceCounter.
//
// Ticks are the timer's own unit: ProfFrequency converts them to time, ProfToQpc to QueryPerformanceCounter ticks for
// readers that count in those (the core's frame profiler, the tests' draw split).
#pragma once
#include <windows.h>
#include <intrin.h>
#include <atomic>
#include <cstdint>

namespace sa12
{
namespace proftime
{
inline bool Invariant()
{
    int r[4];
    __cpuid(r, 0x80000000);
    if (static_cast<unsigned>(r[0]) < 0x80000007u) return false;
    __cpuid(r, 0x80000007);
    return (r[3] & (1 << 8)) != 0;
}
struct Base
{
    bool tsc;
    uint64_t tsc0;
    int64_t qpc0, qpcFrequency;
    Base() : tsc(Invariant()), tsc0(__rdtsc())
    {
        LARGE_INTEGER q, f;
        QueryPerformanceCounter(&q); QueryPerformanceFrequency(&f);
        qpc0 = q.QuadPart; qpcFrequency = f.QuadPart;
    }
};
inline const Base& TheBase() { static const Base b; return b; }
// QueryPerformanceCounter ticks per timer tick, as ProfFrequency learned it last (it runs every frame on the game thread)
inline std::atomic<double> g_qpcPerTick{ 0.0 };
// Set when the module loads (dynamic initialisation): ProfNow reads it with no guard for a function-local static.
inline const bool g_tsc = TheBase().tsc;
}  // namespace proftime

inline uint64_t ProfNow()
{
    if (proftime::g_tsc) return __rdtsc();
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    return uint64_t(q.QuadPart);
}

// Timer ticks per second. Reads QueryPerformanceCounter: for reports, not per draw.
inline double ProfFrequency()
{
    const proftime::Base& b = proftime::TheBase();
    if (!b.tsc) return double(b.qpcFrequency);
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    const uint64_t t = __rdtsc();
    const double seconds = double(q.QuadPart - b.qpc0) / double(b.qpcFrequency);
    if (seconds < 0.05) return 3.0e9;   // the first 50 ms: a nominal rate, not kept (the next call learns again)
    const double rate = double(t - b.tsc0) / seconds;
    proftime::g_qpcPerTick.store(double(b.qpcFrequency) / rate, std::memory_order_relaxed);
    return rate;
}

// Timer ticks as QueryPerformanceCounter ticks, with the rate ProfFrequency learned last: cheap enough per draw.
inline uint64_t ProfToQpc(uint64_t ticks)
{
    const proftime::Base& b = proftime::TheBase();
    if (!b.tsc) return ticks;
    double k = proftime::g_qpcPerTick.load(std::memory_order_relaxed);
    if (k <= 0.0) k = double(b.qpcFrequency) / ProfFrequency();   // learns the rate once 50 ms have passed
    return uint64_t(double(ticks) * k);
}
}  // namespace sa12
