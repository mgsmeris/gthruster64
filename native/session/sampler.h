// Stacks of the threads a frame is made by, taken while a frame runs long (session/recorder.h). The thread that takes them sleeps
// until a frame is older than usual, so in a game that runs evenly it wakes about once a frame and stops nobody.
//
// A stack is taken by stopping its thread. What that costs the game thread is counted and timed stop by stop, so a recording says
// what its own stacks took from the game, and a frame that ran long says how much of it the thread stood still or had no processor.
//
// About twenty times a second, at moments that have nothing to do with the frames, it also takes one stack of the game thread: over a
// session these tell what the time is that no scope names.
//
// Windows ends the waits of all threads on common clock interrupts. The Lua cost recorder waits on a timer as well (luacost.cpp), so a
// stack taken straight after a wait would find the game thread busy with that recorder far more often than it is. Every stack is
// therefore taken a random time after the wait (DelayAtRandom).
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
// The game thread while a frame was sampled.
struct GameThreadSeen
{
    uint32_t stops;                     // by the sampler
    uint64_t stoppedTicks, longestStop;
    uint64_t watchedTicks, ranTicks;    // from its first stack to its last: the time that passed, and the processor time it had of it
};
struct SampledFrame
{
    static constexpr size_t MaxStacks = 36, StacksPerKind = MaxStacks / size_t(ThreadKind::Count);
    uint32_t number;
    uint32_t stacks;
    uint64_t samplerTicks;              // the sampler's own time on the frame's stacks, of all threads, the unwinding included
    GameThreadSeen game;
    uint16_t samples[size_t(ThreadKind::Count)];
    SampledStack stack[MaxStacks];
};

// The game thread at a moment chosen at random.
struct SampledMoment
{
    static constexpr int MaxDepth = 16;
    uint64_t time;
    uint32_t depth;
    uint64_t address[MaxDepth];
};

class StackSampler
{
public:
    // The return addresses of `thread`, innermost first, and how long the thread stood still for them.
    using StackOfFn = int (*)(void* thread, uint64_t* out, int capacity, uint64_t* stoppedTicks);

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
    Ring<SampledMoment, 256> moments;
    Ring<uint64_t, 256> momentTimes;                                    // the same moments, for whoever knows the scopes
    std::atomic<uint64_t> samplesTaken{ 0 }, samplerTicks{ 0 };         // in all; the time is the sampler's own, the unwinding included
    // The game thread's stops: how many, how long in all, and the longest since TakeLongestStop.
    std::atomic<uint64_t> gameStops{ 0 }, gameStoppedTicks{ 0 };
    uint64_t TakeLongestStop() { return gameLongestStop_.exchange(0, std::memory_order_relaxed); }      // worker

private:
    static constexpr double PeriodMs = 2, LongestSampledMs = 500, IdleMs = 50;
    static constexpr double LeastMomentMs = 25, MostMomentMs = 75;      // between two moments
    static constexpr double MostDelayMs = 1;                            // no less than the time between two clock interrupts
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
        while (Sleep((std::min)(waitMs, UntilMomentMs())))
        {
            waitMs = IdleMs;
            const uint64_t sampleFrom = sampleFrom_.load(std::memory_order_relaxed);
            if (__rdtsc() >= momentAt_) TakeMoment(sampleFrom != NoLimit);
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
            DelayAtRandom();
            uint32_t numberNow;
            if (!clock.Read(numberNow, start) || numberNow != number) { waitMs = 0; continue; }     // it ended meanwhile
            if (!sampled)
            {
                sampled = number;
                frameStart_ = start;
                seen_ = {};
                firstAt_ = 0;
            }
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

    // 0 to 1, evenly spread.
    double Random()
    {
        random_ ^= random_ << 13; random_ ^= random_ >> 7; random_ ^= random_ << 17;        // xorshift64
        return double(random_ % 1024) / 1024;
    }
    // Without a wait, which would end on a clock interrupt again. Only this thread's processor time.
    void DelayAtRandom()
    {
        const uint64_t until = __rdtsc() + uint64_t(MostDelayMs * Random() * ticksPerMs_);
        while (__rdtsc() < until) YieldProcessor();
    }

    double UntilMomentMs() const
    {
        const uint64_t now = __rdtsc();
        return now >= momentAt_ ? 0 : double(momentAt_ - now) / ticksPerMs_;
    }
    void TakeMoment(bool playing)
    {
        momentAt_ = __rdtsc() + uint64_t((LeastMomentMs + (MostMomentMs - LeastMomentMs) * Random()) * ticksPerMs_);
        if (!playing || game_ >= watched_.size()) return;
        DelayAtRandom();
        SampledMoment m;
        m.time = __rdtsc();
        momentTimes.Push(m.time);       // before the stack is read: the game thread's notes go on, and are not read twice
        m.depth = uint32_t(StackOf(watched_[game_], m.address, SampledMoment::MaxDepth));
        samplerTicks.fetch_add(__rdtsc() - m.time, std::memory_order_relaxed);
        moments.Push(m);
    }

    // One stack of `w`. A stop of the game thread is counted and timed.
    int StackOf(const Watched& w, uint64_t* out, int capacity)
    {
        uint64_t stopped = 0;
        const int depth = stackOf_(w.handle, out, capacity, &stopped);
        samplesTaken.fetch_add(1, std::memory_order_relaxed);
        if (w.kind != ThreadKind::Game) return depth;
        gameStops.fetch_add(1, std::memory_order_relaxed);
        gameStoppedTicks.fetch_add(stopped, std::memory_order_relaxed);
        if (stopped > gameLongestStop_.load(std::memory_order_relaxed)) gameLongestStop_.store(stopped, std::memory_order_relaxed);
        seen_.stops++;
        seen_.stoppedTicks += stopped;
        seen_.longestStop = (std::max)(seen_.longestStop, stopped);
        return depth;
    }

    // The game thread in every round, and one of the others: the render thread in every second round, the draw workers in turn in
    // the rounds between. Those mostly wait for work, and one that is stopped when its work arrives begins it late.
    void SampleAll()
    {
        const uint64_t before = __rdtsc();
        if (game_ < watched_.size())
        {
            Sample(watched_[game_]);
            // what the thread has run so far, by Windows' count of its processor cycles, which are the clock's ticks
            ULONG64 ran = 0;
            if (QueryThreadCycleTime(watched_[game_].handle, &ran))
            {
                const uint64_t now = __rdtsc();
                if (!firstAt_) { firstAt_ = now; firstRan_ = ran; }
                seen_.watchedTicks = now - firstAt_;
                seen_.ranTicks = ran - firstRan_;
            }
        }
        if (!turns_.empty()) Sample(watched_[turns_[round_++ % turns_.size()]]);
        frameTicks_ += __rdtsc() - before;
    }
    void Sample(const Watched& w)
    {
        longframe::Stack stack;
        stack.count = StackOf(w, stack.rip, longframe::MaxDepth);
        stacks_[size_t(w.kind)].Add(stack);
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
                f->samplerTicks = frameTicks_;
                f->game = seen_;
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
        samplerTicks.fetch_add(frameTicks_, std::memory_order_relaxed);
        frameTicks_ = 0;
        for (longframe::ThreadStacks& s : stacks_) s.Clear();
    }

    void CloseThreads()
    {
        for (const Watched& w : watched_) CloseHandle(w.handle);
        watched_.clear();
        turns_.clear();
        game_ = NoThread;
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

        size_t renderAt = NoThread;
        for (size_t i = 0; i < watched_.size(); i++)
        {
            if (watched_[i].kind == ThreadKind::Game) game_ = i;
            if (watched_[i].kind == ThreadKind::Render) renderAt = i;
        }
        for (size_t i = 0; i < watched_.size(); i++)
        {
            if (watched_[i].kind != ThreadKind::DrawWorker) continue;
            if (renderAt != NoThread) turns_.push_back(renderAt);
            turns_.push_back(i);
        }
        if (turns_.empty() && renderAt != NoThread) turns_.push_back(renderAt);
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
    GameThreadSeen seen_{};                         // in the frame that is sampled
    uint64_t firstAt_ = 0, firstRan_ = 0;           // the game thread's first stack of that frame: when, and what it had run by then
    std::atomic<uint64_t> gameLongestStop_{ 0 };
    uint64_t momentAt_ = 0, random_ = 0x9E3779B97F4A7C15ull;
    static constexpr size_t NoThread = ~size_t(0);
    std::vector<Watched> watched_;
    size_t game_ = NoThread;                        // the game thread's place in `watched_`
    std::vector<size_t> turns_;                     // the places of the other threads, in the order they are sampled
    size_t round_ = 0;
    DWORD lastGame_ = 0, lastRender_ = 0;
    ULONGLONG lookedAt_ = 0;
};
}
