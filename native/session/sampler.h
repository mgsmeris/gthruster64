// Stacks of the threads a frame is made by, taken while a frame runs long (session/recorder.h). The thread that takes them sleeps
// until a frame is older than usual, so in a game that runs evenly it wakes about once a frame and stops nobody.
#pragma once
#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <vector>
#include "../engine/longframe.h"
#include "format.h"
#include "ring.h"

namespace session
{
// The frame the game thread is in: written at the end of each frame, read by the sampler.
class FrameClock
{
public:
    void Begin(uint32_t number, uint64_t time)
    {
        start_.store(0, std::memory_order_release);     // between two frames: Read says no
        number_.store(number, std::memory_order_release);
        start_.store(time, std::memory_order_release);
    }
    bool Read(uint32_t& number, uint64_t& start) const
    {
        start = start_.load(std::memory_order_acquire);
        number = number_.load(std::memory_order_acquire);
        return start && start_.load(std::memory_order_acquire) == start;
    }

private:
    std::atomic<uint64_t> start_{ 0 };
    std::atomic<uint32_t> number_{ 0 };
};

struct SampledStack
{
    ThreadKind kind;
    uint8_t depth;
    uint16_t samples;
    uint64_t address[longframe::MaxDepth];
};
struct SampledFrame
{
    static constexpr size_t MaxStacks = 36, StacksPerKind = MaxStacks / size_t(ThreadKind::Count);
    uint32_t number;
    uint32_t stacks;
    uint64_t suspendedTicks;
    uint16_t samples[size_t(ThreadKind::Count)];
    SampledStack stack[MaxStacks];
};

class StackSampler
{
public:
    using StackOfFn = int (*)(void* thread, uint64_t* out, int capacity);

    // From `sampleFrom` ticks on a frame is sampled; one that ends before `keepFrom` is forgotten. Worker.
    void SetLimits(uint64_t sampleFrom, uint64_t keepFrom)
    {
        keepFrom_.store(keepFrom, std::memory_order_relaxed);
        sampleFrom_.store(sampleFrom, std::memory_order_relaxed);
    }
    void SetThreads(unsigned long game, unsigned long render)       // game thread
    {
        gameThread_.store(game, std::memory_order_relaxed);
        renderThread_.store(render, std::memory_order_relaxed);
    }

    bool Start(StackOfFn stackOf, double ticksPerMs)
    {
        stackOf_ = stackOf;
        ticksPerMs_ = ticksPerMs;
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (stop_ && timer_ && stackOf_) thread_ = CreateThread(nullptr, 0, [](void* self) -> DWORD { static_cast<StackSampler*>(self)->Run(); return 0; }, this, 0, nullptr);
        return thread_ != nullptr;
    }
    void Stop()
    {
        if (thread_)
        {
            SetEvent(stop_);
            WaitForSingleObject(thread_, INFINITE);
            CloseHandle(thread_);
        }
        if (timer_) CloseHandle(timer_);
        if (stop_) CloseHandle(stop_);
        thread_ = timer_ = stop_ = nullptr;
    }

    FrameClock clock;
    Ring<SampledFrame, 16> frames;
    std::atomic<uint64_t> samplesTaken{ 0 }, suspendedTicks{ 0 };       // in all

private:
    static constexpr double PeriodMs = 2, LongestSampledMs = 500, IdleMs = 50;
    static constexpr ULONGLONG LookForThreadsMs = 10000;                // draw workers start after the map is up

    struct Watched
    {
        HANDLE handle;
        ThreadKind kind;
    };

    void Run()
    {
        SetThreadDescription(GetCurrentThread(), L"g64 stack sampler");
        uint32_t sampled = 0;           // the frame `stacks_` is of
        double waitMs = IdleMs;
        while (Sleep(waitMs))
        {
            waitMs = IdleMs;
            const uint64_t sampleFrom = sampleFrom_.load(std::memory_order_relaxed);
            uint32_t number;
            uint64_t start;
            if (!clock.Read(number, start)) { waitMs = PeriodMs; continue; }
            if (sampled && number != sampled)
            {
                HandOver(sampled, start);
                sampled = 0;
            }
            const uint64_t now = __rdtsc();
            const double ageMs = now > start ? double(now - start) / ticksPerMs_ : 0;
            if (sampleFrom == NoLimit) continue;
            const double fromMs = double(sampleFrom) / ticksPerMs_;
            if (ageMs < fromMs)
            {
                LookForThreads();
                waitMs = fromMs - ageMs;
                continue;
            }
            if (ageMs > LongestSampledMs) { waitMs = sampled ? PeriodMs * 4 : IdleMs; continue; }
            if (!sampled) { sampled = number; frameStart_ = start; }
            SampleAll();
            waitMs = PeriodMs;
        }
        CloseThreads();
    }

    // False when the sampler is to stop.
    bool Sleep(double ms)
    {
        LARGE_INTEGER due;
        due.QuadPart = -(std::max)(LONGLONG(ms * 10000), LONGLONG(1000));       // 100 ns units, at least 0.1 ms
        SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE);
        const HANDLE waits[] = { stop_, timer_ };
        return WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0;
    }

    void SampleAll()
    {
        const uint64_t before = __rdtsc();
        for (const Watched& w : watched_)
        {
            longframe::Stack stack;
            stack.count = stackOf_(w.handle, stack.rip, longframe::MaxDepth);
            stacks_[size_t(w.kind)].Add(stack);
            samplesTaken.fetch_add(1, std::memory_order_relaxed);
        }
        frameTicks_ += __rdtsc() - before;
    }

    // The frame after `number` began at `end`.
    void HandOver(uint32_t number, uint64_t end)
    {
        if (end - frameStart_ >= keepFrom_.load(std::memory_order_relaxed))
        {
            if (SampledFrame* f = frames.Claim())
            {
                f->number = number;
                f->stacks = 0;
                f->suspendedTicks = frameTicks_;
                for (size_t k = 0; k < size_t(ThreadKind::Count); k++)
                {
                    f->samples[k] = uint16_t((std::min)(stacks_[k].Samples(), int(UINT16_MAX)));
                    for (const longframe::ThreadStacks::Seen& seen : stacks_[k].Top(SampledFrame::StacksPerKind))
                    {
                        SampledStack& s = f->stack[f->stacks++];
                        s.kind = ThreadKind(k);
                        s.depth = uint8_t(seen.stack.count);
                        s.samples = uint16_t((std::min)(seen.samples, int(UINT16_MAX)));
                        std::copy_n(seen.stack.rip, seen.stack.count, s.address);
                    }
                }
                frames.Commit();
            }
        }
        suspendedTicks.fetch_add(frameTicks_, std::memory_order_relaxed);
        frameTicks_ = 0;
        for (longframe::ThreadStacks& s : stacks_) s.Clear();
    }

    void CloseThreads()
    {
        for (const Watched& w : watched_) CloseHandle(w.handle);
        watched_.clear();
    }

    // The game thread, the render thread, and every thread named as a draw worker (matsys/parallel_draws.cpp).
    void LookForThreads()
    {
        const DWORD game = gameThread_.load(std::memory_order_relaxed), render = renderThread_.load(std::memory_order_relaxed);
        const ULONGLONG now = GetTickCount64();
        if (!game || (game == lastGame_ && render == lastRender_ && now - lookedAt_ < LookForThreadsMs)) return;
        lookedAt_ = now; lastGame_ = game; lastRender_ = render;
        CloseThreads();
        const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (all == INVALID_HANDLE_VALUE) return;
        THREADENTRY32 t{ sizeof t };
        for (BOOL more = Thread32First(all, &t); more; more = Thread32Next(all, &t))
        {
            if (t.th32OwnerProcessID != GetCurrentProcessId()) continue;
            const HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, t.th32ThreadID);
            if (!h) continue;
            ThreadKind kind = t.th32ThreadID == game ? ThreadKind::Game : t.th32ThreadID == render ? ThreadKind::Render : ThreadKind::Count;
            PWSTR name = nullptr;
            if (kind == ThreadKind::Count && SUCCEEDED(GetThreadDescription(h, &name)) && name)
            {
                if (!wcscmp(name, L"g64 draw worker")) kind = ThreadKind::DrawWorker;
                LocalFree(name);
            }
            if (kind == ThreadKind::Count) CloseHandle(h);
            else watched_.push_back({ h, kind });
        }
        CloseHandle(all);
    }

public:
    static constexpr uint64_t NoLimit = ~0ull;      // nothing is sampled

private:
    StackOfFn stackOf_ = nullptr;
    double ticksPerMs_ = 1;
    HANDLE stop_ = nullptr, timer_ = nullptr, thread_ = nullptr;
    std::atomic<uint64_t> sampleFrom_{ NoLimit }, keepFrom_{ NoLimit };
    std::atomic<unsigned long> gameThread_{ 0 }, renderThread_{ 0 };
    // the sampler's own
    longframe::ThreadStacks stacks_[size_t(ThreadKind::Count)];
    uint64_t frameTicks_ = 0, frameStart_ = 0;
    std::vector<Watched> watched_;
    DWORD lastGame_ = 0, lastRender_ = 0;
    ULONGLONG lookedAt_ = 0;
};
}
