// Our own frame loop for the client (option engine_frame; docs/engine-frame.md).
//
// CEngine::Frame (engine.dll rva 22BF70) is a small function: it waits until the next frame is
// due (the frame limiter), does the engine's end-of-frame bookkeeping, runs the host state
// machine (input, Lua, simulation, render submit) and applies a state change. FrameLoop is that
// function, written so that
//   - the limiter's wait is a scheduled wait: the core scheduler's workers run the idle work
//     (the collector's turn, gcworker.h) while the game thread sleeps;
//   - the game thread is never more than MaxFramesAhead frames ahead of the render thread;
//   - the jobs a frame's stages submit (bones, particles, view setup) are all done when it ends;
//   - Lua is entered by the game thread only, or by the one worker that holds the offered turn.
//
// Everything the loop needs from the engine arrives through Stages, so the loop runs unchanged
// against a fake engine in engineframetest.cpp. frame.cpp binds Stages to engine.dll.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "../core/g64core.h"

namespace engineframe
{
constexpr uint64_t MaxFramesAhead = 2;
constexpr float LimiterSlackMs = 2.25f;     // the engine's own client margin: wake this early, then spin
constexpr int MaxLimiterSleepMs = 200;      // the engine's longest single sleep

// CEngine's timing fields, from offset 18h of the object.
struct Clock
{
    double current;         // time of this frame
    double previous;        // time of the last one
    float frameTime;        // current - previous
    float minFrameTime;     // the limiter's target (1 / fps_max)
};
static_assert(offsetof(Clock, current) == 0 && offsetof(Clock, previous) == 8 &&
              offsetof(Clock, frameTime) == 0x10 && offsetof(Clock, minFrameTime) == 0x14, "CEngine field layout");

// Milliseconds the limiter sleeps once, as the engine computes them: the time left to the target
// less the slack, truncated, at most MaxLimiterSleepMs. Zero means spin and ask again.
inline int LimiterSleepMs(float minFrameTime, float frameTime)
{
    const int ms = static_cast<int>((minFrameTime - frameTime) * 1000.0f - LimiterSlackMs);
    return ms < 0 ? 0 : (ms > MaxLimiterSleepMs ? MaxLimiterSleepMs : ms);
}

// Keeps the game thread within MaxFramesAhead frames of the render thread. Frames count from 1.
// Begin runs on the game thread; RenderDone on whichever thread learns that the render thread has
// finished a frame; Close wakes a waiting Begin for good (shutdown).
class Pacer
{
public:
    explicit Pacer(uint64_t maxAhead = MaxFramesAhead) : maxAhead_(maxAhead) {}

    // Waits until frame n (the next one) is at most maxAhead past the last finished render frame.
    // Returns n, or 0 once closed.
    uint64_t Begin()
    {
        const uint64_t n = started_ + 1;
        bool waited = false;
        for (;;)
        {
            const uint64_t epoch = epoch_.load(std::memory_order_acquire);
            if (closed_.load(std::memory_order_acquire)) return 0;
            if (n - rendered_.load(std::memory_order_acquire) <= maxAhead_) break;
            waited = true;
            epoch_.wait(epoch, std::memory_order_acquire);
        }
        started_ = n;
        if (waited) stalls_++;
        return n;
    }

    void RenderDone(uint64_t frame)
    {
        uint64_t seen = rendered_.load(std::memory_order_relaxed);
        while (frame > seen && !rendered_.compare_exchange_weak(seen, frame, std::memory_order_acq_rel)) {}
        Wake();
    }

    void Close() { closed_.store(true, std::memory_order_release); Wake(); }

    uint64_t Started() const { return started_; }
    uint64_t Stalls() const { return stalls_; }

private:
    void Wake() { epoch_.fetch_add(1, std::memory_order_acq_rel); epoch_.notify_all(); }

    const uint64_t maxAhead_;
    uint64_t started_ = 0, stalls_ = 0;       // game thread only
    std::atomic<uint64_t> rendered_{ 0 }, epoch_{ 0 };
    std::atomic<bool> closed_{ false };
};

// Work that may use the game thread's idle time. The game thread offers it before a wait and
// takes it back after; Run happens on a scheduler worker in between. For the collector:
// gcworker::Offer, gcworker::RunTurn and gcworker::TakeBack.
struct IdleWork
{
    bool (*Offer)(double ms);       // game thread; false: nothing to run this time
    void (*Run)();                  // scheduler worker; must end soon after TakeBack asks, and may find the offer gone
    void (*TakeBack)();             // game thread, right after the wait, before anything else runs
};

using SleepFn = void (*)(unsigned ms);

// A wait of the game thread with idle work running meanwhile: the limiter's sleep, the wait for
// the render thread. The idle work, when it takes the offer, runs as a frame-priority job during
// the wait; the window is closed (taken back and the job finished) before the wait returns.
class IdleWindow
{
public:
    IdleWindow(const G64Core& core, const IdleWork& work, SleepFn sleep) : core_(core), work_(work), sleep_(sleep) {}

    // The limiter's wait: sleep for ms.
    void Wait(unsigned ms)
    {
        Around(ms, [this, ms] { sleep_(ms); return 0; });
        waits_++;
    }

    // Runs wait() (anything that blocks the game thread without entering Lua) with the idle work on
    // the scheduler meanwhile. budgetMs is how long the idle work may run if the wait lasts that
    // long; a wait of unknown length gets a short one. Returns what wait() returns.
    // A wait inside an open window offers nothing more: the thread pool's YieldWait runs queued pool
    // jobs on the waiting thread, and such a job may reach another hooked wait.
    template <typename WaitFn>
    auto Around(double budgetMs, WaitFn&& wait)
    {
        const bool offered = !open_ && work_.Offer && work_.Offer(budgetMs);
        if (offered)
        {
            open_ = true;
            core_.Submit(&IdleWindow::RunJob, this, G64_FRAME, &done_);
            offers_++;
        }
        auto result = wait();
        if (offered)
        {
            work_.TakeBack();
            core_.Wait(&done_, G64_FRAME);   // a job that never started runs here and finds the offer gone
            open_ = false;
        }
        return result;
    }

    uint64_t Waits() const { return waits_; }
    uint64_t Offers() const { return offers_; }

private:
    static void RunJob(void* self) { static_cast<IdleWindow*>(self)->work_.Run(); }

    const G64Core& core_;
    IdleWork work_;
    SleepFn sleep_;
    G64Counter done_{};
    bool open_ = false;                 // between an accepted Offer and the end of its TakeBack (game thread only)
    uint64_t waits_ = 0, offers_ = 0;
};

// Jobs submitted by a frame's stages; Join waits for all of them, helping with frame-priority work.
class FrameJobs
{
public:
    explicit FrameJobs(const G64Core& core) : core_(core) {}
    void Submit(G64JobFn fn, void* ctx) { core_.Submit(fn, ctx, G64_FRAME, &pending_); }
    void Join() { core_.Wait(&pending_, G64_FRAME); }

private:
    const G64Core& core_;
    G64Counter pending_{};
};

// The parts of a frame the engine has no profiler scope for.
enum class FramePart { LimiterWait, RenderWait, Start, JobsWait, BetweenFrames, Count };

// One engine, as the loop sees it. All calls come from the game thread.
struct Stages
{
    void* ctx;
    double (*Now)(void* ctx);                         // Plat_FloatTime
    bool (*FrameDue)(void* ctx, float frameTime);     // CEngine::FilterTime: the limiter's verdict, and its bookkeeping
    float (*NegativeFrameTime)(void* ctx);            // frame time to use when the clock went backwards
    void (*BeginFrame)(void* ctx, float frameTime);   // the engine's work between the limiter and the stages
    void (*RunStages)(void* ctx, uint64_t frame, float frameTime);   // host frame: input, Lua, simulation, render submit; state change
    void (*Part)(void* ctx, FramePart part, bool begins) = nullptr;  // optional: around the loop's own parts; the limiter's only when a frame is not due yet
};

class FrameLoop
{
public:
    FrameLoop(const Stages& stages, Pacer& pacer, IdleWindow& idle, FrameJobs& jobs)
        : s_(stages), pacer_(pacer), idle_(idle), jobs_(jobs) {}

    // One CEngine::Frame. Returns without running a frame once the pacer is closed.
    void Run(Clock& c)
    {
        if (c.previous == 0.0)      // the very first frame: the limiter learns its target, time starts one frame ago
        {
            s_.FrameDue(s_.ctx, 0.0f);
            c.previous = s_.Now(s_.ctx) - c.minFrameTime;
        }
        bool limited = false;
        for (;;)
        {
            c.current = s_.Now(s_.ctx);
            c.frameTime = static_cast<float>(c.current - c.previous);
            if (c.frameTime < 0.0f) c.frameTime = s_.NegativeFrameTime(s_.ctx);
            if (s_.FrameDue(s_.ctx, c.frameTime)) break;
            if (!limited) Part(FramePart::LimiterWait, true);
            limited = true;
            if (const int ms = LimiterSleepMs(c.minFrameTime, c.frameTime)) idle_.Wait(static_cast<unsigned>(ms));
        }
        if (limited) Part(FramePart::LimiterWait, false);
        Part(FramePart::RenderWait, true);
        const uint64_t frame = pacer_.Begin();
        Part(FramePart::RenderWait, false);
        if (!frame) return;
        s_.BeginFrame(s_.ctx, c.frameTime);
        s_.RunStages(s_.ctx, frame, c.frameTime);
        Part(FramePart::JobsWait, true);
        jobs_.Join();
        Part(FramePart::JobsWait, false);
        c.previous = c.current;
    }

    // Any thread. After this Run returns at once; a Run waiting for the render thread wakes.
    void Shutdown() { pacer_.Close(); }

private:
    void Part(FramePart part, bool begins) const { if (s_.Part) s_.Part(s_.ctx, part, begins); }

    Stages s_;
    Pacer& pacer_;
    IdleWindow& idle_;
    FrameJobs& jobs_;
};

// ---- engine.dll (frame.cpp) -----------------------------------------------------------------
// Statistics for the 30 s log.
struct Stats
{
    uint64_t frames, limiterWaits, idleOffers, renderStalls, engineFrames;   // engineFrames: left to the engine's own function (a diagnostic is on)
};

// nullptr when every site is the known build, else why not. engine: the module's base.
const char* CheckSites(const unsigned char* engine);

// Game thread, between frames, after CheckSites. Replaces CEngine::Frame with FrameLoop::Run.
// core must outlive the hook; idle may be empty (nothing runs in the limiter's sleep).
// Returns nullptr when installed, else why not.
const char* Install(unsigned char* engine, const G64Core* core, const IdleWork& idle);

// Game thread, between frames. The frame in progress, if any, ends normally.
void Remove();

Stats ReadStats();
// Game thread. `part` is called there right before (true) and after (false) each part of a frame. Null: nobody asks.
void SetPartObserver(void (*part)(FramePart part, bool begins));
// The Windows id of the thread that runs CEngine::Frame (the game thread), 0 before the first frame. Any thread.
unsigned long FrameThreadId();

// The window the limiter uses; other waits of the game thread use it too. Null before Install and after Remove.
IdleWindow* Idle();

// Step 4 of CEngine::Frame (fs_report_sync_opens, a file system diagnostic) is not reproduced. The
// engine runs it only when its gate is non-zero: the convar "async_serialize" (a static ConVar at engine.dll rva
// D9D010; D9D048 is its m_pParent, which points to itself), read through that pointer. Then the whole frame is
// left to the engine's own function (the fallback). convar: the ConVar object, null when
// the gate is not initialised yet. A string override on the convar counts as on: its value is not read here.
inline bool FileSystemDiagnosticOn(const unsigned char* convar)
{
    constexpr size_t OffOverride = 0x78, OffInt = 0x58;
    if (!convar) return true;
    const unsigned char* text = *reinterpret_cast<const unsigned char* const*>(convar + OffOverride);
    if (text && *text) return true;
    int value;
    memcpy(&value, convar + OffInt, sizeof value);
    return value != 0;
}
}
