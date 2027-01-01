// The helpers behind G64Core's TeamRun: a few threads that take shares of one loop of the game thread.
//
// A loop is announced in one cache line. Its gate holds the number of the loop and the places still free; a helper takes a
// place with one compare-exchange, so closing the gate (one exchange) tells the caller exactly who came. Whoever did not
// come before that can no longer join, and the caller waits only for those who did. Helpers asleep cost the caller nothing
// unless the loop proves long enough to pay for waking one; that one wakes the next.
//
// Included by g64core.cpp alone, which gives it the scheduler and the profiler.
#pragma once
#include <windows.h>
#include <intrin.h>
#include <immintrin.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <utility>
#include <vector>
#include "g64core.h"

#pragma warning(push)
#pragma warning(disable : 4324)     // padded by alignas: wanted, each group of members has its own cache line

namespace frameteam
{
constexpr int MostHelpers = 4;

// The cores this process may use, of the fastest kind, and the logical processors of all kinds.
struct Processors { int cores = 0, logical = 0; };

inline Processors CountProcessors()
{
    DWORD_PTR allowed = 0, present = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &allowed, &present);
    const bool restricted = allowed && allowed != present;      // zero: the process spans processor groups

    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
    std::vector<unsigned char> buffer(bytes);
    Processors found;
    if (!bytes || !GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &bytes))
        return found;
    BYTE fastest = 0;
    for (DWORD at = 0; at < bytes;)
    {
        const auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data() + at);
        at += info->Size;
        KAFFINITY mask = info->Processor.GroupMask[0].Mask;
        if (restricted) mask = info->Processor.GroupMask[0].Group == 0 ? mask & allowed : 0;
        if (!mask) continue;
        found.logical += static_cast<int>(__popcnt64(mask));
        if (info->Processor.EfficiencyClass > fastest) { fastest = info->Processor.EfficiencyClass; found.cores = 0; }
        if (info->Processor.EfficiencyClass == fastest) found.cores++;
    }
    return found;
}

// Four cores stay free of helpers: the game thread, the render thread, the graphics driver and the other workers. Without
// hyperthreads, half of what is left after those four stays free as well.
constexpr int PlanHelpers(const Processors& p)
{
    constexpr int CoresLeftFree = 4;
    return std::clamp((std::min)(p.cores - CoresLeftFree, (p.logical - CoresLeftFree) / 2), 0, MostHelpers);
}

// The CPU sets of the fast cores the calling thread was not given, when they are enough for `helpers`; empty: left to Windows.
inline std::vector<ULONG> SetsBesideThisThread(int helpers)
{
    ULONG own = 0;
    GetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0, &own);
    std::vector<ULONG> taken(own);
    if (!own || !GetThreadSelectedCpuSets(GetCurrentThread(), taken.data(), own, &own)) return {};

    ULONG bytes = 0;
    GetSystemCpuSetInformation(nullptr, 0, &bytes, GetCurrentProcess(), 0);
    std::vector<unsigned char> buffer(bytes);
    if (!bytes || !GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()), bytes, &bytes, GetCurrentProcess(), 0))
        return {};
    std::vector<ULONG> sets;
    std::vector<std::pair<WORD, BYTE>> cores;
    BYTE fastest = 0;
    for (ULONG at = 0; at < bytes;)
    {
        const auto* info = reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data() + at);
        at += info->Size;
        if (info->Type != CpuSetInformation) continue;
        const auto& set = info->CpuSet;
        if (set.EfficiencyClass > fastest) { fastest = set.EfficiencyClass; sets.clear(); cores.clear(); }
        if (set.EfficiencyClass < fastest || std::find(taken.begin(), taken.end(), set.Id) != taken.end()) continue;
        sets.push_back(set.Id);
        const std::pair<WORD, BYTE> core{ set.Group, set.CoreIndex };
        if (std::find(cores.begin(), cores.end(), core) == cores.end()) cores.push_back(core);
    }
    if (static_cast<int>(cores.size()) < helpers) sets.clear();
    return sets;
}

// How a helper that is awake waits for the next loop.
enum class WaitKind { Pause, MonitorAmd, MonitorIntel };     // the latter two halt the core until the cache line is written

inline WaitKind DetectWait()
{
    int leaf[4];
    __cpuid(leaf, 0x80000000);
    if (static_cast<unsigned>(leaf[0]) >= 0x80000001u)
    {
        __cpuid(leaf, 0x80000001);
        if (leaf[2] & (1 << 29)) return WaitKind::MonitorAmd;
    }
    __cpuid(leaf, 0);
    if (leaf[0] >= 7)
    {
        __cpuidex(leaf, 7, 0);
        if (leaf[2] & (1 << 5)) return WaitKind::MonitorIntel;
    }
    return WaitKind::Pause;
}

class Team
{
public:
    using RecordFn = void (*)(int id, uint64_t ticks);
    using NameFn = void (*)(const char* name);

    // Any thread, once, before anything else. Says how many helpers StartHelpers will make.
    int Plan(RecordFn record, NameFn nameThread)
    {
        record_ = record;
        nameThread_ = nameThread;
        wait_ = DetectWait();
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        ticksPerUs_ = (std::max)(1.0, double(frequency.QuadPart) / 1e6);
        planned_ = PlanHelpers(CountProcessors());
        return planned_;
    }

    // Once, on a thread that has time. Loops run with the helpers there are so far.
    void StartHelpers()
    {
        for (int i = 0; i < planned_; i++)
        {
            HANDLE thread = CreateThread(nullptr, 0, &Team::HelperThread, this, 0, nullptr);
            if (!thread) return;
            CloseHandle(thread);
            helpers_.fetch_add(1, std::memory_order_release);
        }
    }

    int Planned() const { return planned_; }

    // Helpers come to the thread that calls Begin, Rest or Place; before any of these, to whoever asks first.
    int Run(const G64Loop& loop)
    {
        if (!loop.count) return 0;
        const uint32_t step = (std::max)(loop.step, 1u);
        const uint32_t pieces = (loop.count - 1) / step + 1;
        const int wanted = std::clamp(loop.threads - 1, 0, helpers_.load(std::memory_order_acquire));
        const int places = static_cast<int>((std::min)(pieces - 1, static_cast<uint32_t>(wanted)));
        const DWORD gameThread = gameThread_.load(std::memory_order_relaxed);
        if (places == 0 || closed_.load(std::memory_order_relaxed) || (gameThread && gameThread != GetCurrentThreadId()) ||
            busy_.exchange(true, std::memory_order_acquire))
        {
            RunAlone(loop, step);
            return 0;
        }
        if (!usedInFrame_.load(std::memory_order_relaxed)) NoteFirstLoop();

        line_.loop = &loop;
        line_.count = loop.count;
        line_.step = step;
        line_.places = static_cast<uint32_t>(places);
        line_.rounding = _mm_getcsr();
        line_.finished.store(0, std::memory_order_relaxed);
        line_.next.store(0, std::memory_order_relaxed);
        number_++;
        line_.gate.store(number_ << PlaceBits | static_cast<uint64_t>(places), std::memory_order_release);

        CallerShare(loop, step);

        const uint64_t left = line_.gate.exchange(number_ << PlaceBits, std::memory_order_acq_rel) & PlaceMask;
        const uint32_t joined = static_cast<uint32_t>(places) - static_cast<uint32_t>(left);
        constexpr int SpinsBeforeYield = 4000;      // a helper that lost its processor in the middle of a piece
        for (int spin = 0; line_.finished.load(std::memory_order_acquire) != joined; spin++)
            if (spin < SpinsBeforeYield) _mm_pause(); else SwitchToThread();

        loops_.fetch_add(1, std::memory_order_relaxed);
        if (joined) helped_.fetch_add(1, std::memory_order_relaxed);
        busy_.store(false, std::memory_order_release);
        return static_cast<int>(joined);
    }

    // Game thread. Helpers wait awake between Begin and End if one of the last frames had a loop. Those asleep are woken here
    // only if the first loop usually comes before they would fall asleep again; otherwise that loop wakes them.
    void Begin()
    {
        gameThread_.store(GetCurrentThreadId(), std::memory_order_relaxed);
        const bool used = usedInFrame_.exchange(false, std::memory_order_relaxed);
        framesUnused_ = used ? 0 : (std::min)(framesUnused_ + 1, FramesRemembered + 1);
        frameStart_ = Now();
        if (resting_ || framesUnused_ > FramesRemembered) return;
        if (++frameNumber_ == 0) frameNumber_ = 1;      // 0 means no frame
        awakeFrame_.store(frameNumber_, std::memory_order_relaxed);
        if (firstLoopDelay_ < LongestGap() && asleep_.load(std::memory_order_relaxed) > 0) WakeOne();
    }

    void End() { if (awakeFrame_.load(std::memory_order_relaxed)) awakeFrame_.store(0, std::memory_order_relaxed); }

    // Game thread. At rest (menu, load, window in the background) a frame keeps nobody awake.
    void Rest(bool rest)
    {
        gameThread_.store(GetCurrentThreadId(), std::memory_order_relaxed);
        resting_ = rest;
        if (rest) End();
    }

    // Game thread, after it was given its processors: the helpers take the other cores.
    void Place()
    {
        gameThread_.store(GetCurrentThreadId(), std::memory_order_relaxed);
        std::vector<ULONG> sets = SetsBesideThisThread(planned_);
        AcquireSRWLockExclusive(&placementLock_);
        placement_.swap(sets);
        ReleaseSRWLockExclusive(&placementLock_);
        placementVersion_.fetch_add(1, std::memory_order_release);
    }

    // Process exit: the helpers are gone.
    void Close() { closed_.store(true, std::memory_order_relaxed); }

    void Read(G64TeamStats& stats) const
    {
        stats.helpers = helpers_.load(std::memory_order_acquire);
        stats.asleep = asleep_.load(std::memory_order_relaxed);
        stats.haltingWait = wait_ != WaitKind::Pause;
        stats.loops = loops_.load(std::memory_order_relaxed);
        stats.helped = helped_.load(std::memory_order_relaxed);
        stats.wakes = wakes_.load(std::memory_order_relaxed);
    }

private:
    static constexpr int PlaceBits = 8;
    static constexpr uint64_t PlaceMask = (1u << PlaceBits) - 1;
    static constexpr int FramesRemembered = 3;
    // After its last share a helper stays awake this long inside a frame that uses the team, and outside one. Halting until the
    // line is written may last most of a frame; spinning takes power and the other half of a core, so it ends sooner.
    static constexpr double HaltingGapUs = 10000, PauseGapUs = 1000, LingerUs = 50;
    // Waking a helper costs the caller about 5 us and the helper arrives after about 15: worth it from this much work left.
    static constexpr double WakePaysUs = 40;

    // Written by the caller while the gate is shut and nobody is inside; read by a helper after it took a place.
    struct alignas(64) Line
    {
        std::atomic<uint64_t> gate{ 0 };        // number of the loop, then the places still free
        std::atomic<uint64_t> next{ 0 };        // first item nobody has taken; 64 bits, as every thread adds once past the end
        const G64Loop* loop = nullptr;
        uint32_t count = 0, step = 0, places = 0;
        uint32_t rounding = 0;                  // the caller's floating-point mode
        std::atomic<uint32_t> finished{ 0 };    // helpers that took a place and are done
    };
    static_assert(sizeof(Line) == 64);

    static uint64_t Now() { LARGE_INTEGER now; QueryPerformanceCounter(&now); return static_cast<uint64_t>(now.QuadPart); }
    uint64_t Ticks(double us) const { return static_cast<uint64_t>(us * ticksPerUs_); }
    uint64_t LongestGap() const { return Ticks(wait_ == WaitKind::Pause ? PauseGapUs : HaltingGapUs); }

    static void RunAlone(const G64Loop& loop, uint32_t step)
    {
        if (loop.enter) loop.enter(loop.ctx, 0);
        for (uint32_t from = 0; from < loop.count;)
        {
            const uint32_t to = loop.count - from > step ? from + step : loop.count;
            loop.body(loop.ctx, from, to, 0);
            from = to;
        }
        if (loop.leave) loop.leave(loop.ctx, 0);
    }

    // Takes one piece and runs it; false when none is left.
    bool RunPiece(const G64Loop& loop, uint32_t count, uint32_t step, int thread)
    {
        const uint64_t from = line_.next.fetch_add(step, std::memory_order_relaxed);
        if (from >= count) return false;
        loop.body(loop.ctx, static_cast<uint32_t>(from), static_cast<uint32_t>((std::min)(from + step, uint64_t(count))), thread);
        return true;
    }

    // While helpers sleep, the pieces done so far tell what the rest will take, asked after 1, 2, 4, 8... pieces.
    void CallerShare(const G64Loop& loop, uint32_t step)
    {
        if (loop.enter) loop.enter(loop.ctx, 0);
        bool mayWake = asleep_.load(std::memory_order_relaxed) > 0;
        const uint64_t start = mayWake ? Now() : 0;
        for (uint32_t done = 1; RunPiece(loop, loop.count, step, 0); done++)
        {
            if (!mayWake || (done & (done - 1))) continue;
            const uint64_t next = line_.next.load(std::memory_order_relaxed);
            if (next >= loop.count || !(line_.gate.load(std::memory_order_relaxed) & PlaceMask)) { mayWake = false; continue; }
            const double left = double(loop.count - next) / step;
            if (double(Now() - start) / done * left < WakePaysUs * ticksPerUs_) continue;
            WakeOne();
            mayWake = false;
        }
        if (loop.leave) loop.leave(loop.ctx, 0);
    }

    void NoteFirstLoop()
    {
        usedInFrame_.store(true, std::memory_order_relaxed);
        firstLoopDelay_ = Now() - frameStart_;
    }

    void WakeOne()
    {
        wakes_.fetch_add(1, std::memory_order_relaxed);
        wakeCount_.fetch_add(1, std::memory_order_release);
        WakeByAddressSingle(&wakeCount_);
    }

    static DWORD WINAPI HelperThread(void* team)
    {
        static_cast<Team*>(team)->Help();
    }

    static bool HasPlace(uint64_t gate, uint64_t served) { return (gate & PlaceMask) && gate >> PlaceBits != served; }

    [[noreturn]] void Help()
    {
        SetThreadDescription(GetCurrentThread(), L"gthruster64 frame helper");
        nameThread_("frame helper");
        uint64_t served = 0;                    // the last loop this helper joined: it does not join it twice
        uint32_t placed = 0;
        uint64_t idleSince = Now();
        uint32_t lastFrame = 0;
        for (;;)
        {
            const uint64_t gate = line_.gate.load(std::memory_order_acquire);
            if (HasPlace(gate, served))
            {
                if (uint64_t expected = gate; !line_.gate.compare_exchange_strong(expected, gate - 1, std::memory_order_acq_rel)) continue;
                served = gate >> PlaceBits;
                HelperShare(static_cast<int>(gate & PlaceMask));
                idleSince = Now();
                continue;
            }
            if (const uint32_t version = placementVersion_.load(std::memory_order_acquire); version != placed)
            {
                placed = version;
                TakePlacement();
            }
            const uint32_t frame = awakeFrame_.load(std::memory_order_relaxed);
            const uint64_t now = Now();
            if (frame != lastFrame) { lastFrame = frame; idleSince = now; }
            if (now - idleSince > (frame ? LongestGap() : Ticks(LingerUs)))
            {
                Sleep(served);
                idleSince = Now();
            }
            else
                WaitForWrite(gate);
        }
    }

    // The place taken is `place` of line_.places; the caller is thread 0.
    void HelperShare(int place)
    {
        const G64Loop& loop = *line_.loop;
        const uint32_t count = line_.count, step = line_.step;
        const int thread = static_cast<int>(line_.places) - place + 1, profId = loop.profId;
        const uint64_t start = profId >= 0 ? Now() : 0;
        bool worked = false;
        if (line_.next.load(std::memory_order_relaxed) < count)     // enter comes before the piece is taken: it may have to wait
        {
            const unsigned own = _mm_getcsr();
            _mm_setcsr(line_.rounding);
            if (loop.enter) loop.enter(loop.ctx, thread);
            while (RunPiece(loop, count, step, thread)) worked = true;
            if (loop.leave) loop.leave(loop.ctx, thread);
            _mm_setcsr(own);
        }
        line_.finished.fetch_add(1, std::memory_order_release);     // from here on the caller may be gone, and its loop with it
        if (worked && profId >= 0) record_(profId, Now() - start);
    }

    // A wake that gets lost between the look at the gate and the wait costs one loop a helper, nothing else.
    void Sleep(uint64_t served)
    {
        uint32_t seen = wakeCount_.load(std::memory_order_acquire);
        asleep_.fetch_add(1, std::memory_order_seq_cst);
        if (!HasPlace(line_.gate.load(std::memory_order_seq_cst), served)) WaitOnAddress(&wakeCount_, &seen, sizeof seen, INFINITE);
        const int others = asleep_.fetch_sub(1, std::memory_order_seq_cst) - 1;
        if (others > 0 && (awakeFrame_.load(std::memory_order_relaxed) || (line_.gate.load(std::memory_order_relaxed) & PlaceMask))) WakeOne();
    }

    // Returns when the line is written or after some 15 us.
    void WaitForWrite(uint64_t seen)
    {
        constexpr unsigned Cycles = 50'000;
        constexpr int Pauses = 256, PausesPerLook = 4;
        switch (wait_)
        {
        case WaitKind::MonitorAmd:
        {
            constexpr unsigned WithTimeout = 2, LightestHalt = 0;
            _mm_monitorx(&line_, 0, 0);
            if (line_.gate.load(std::memory_order_acquire) == seen) _mm_mwaitx(WithTimeout, LightestHalt, Cycles);
            break;
        }
        case WaitKind::MonitorIntel:
        {
            constexpr unsigned LightestHalt = 1;
            _umonitor(&line_);
            if (line_.gate.load(std::memory_order_acquire) == seen) _umwait(LightestHalt, __rdtsc() + Cycles);
            break;
        }
        case WaitKind::Pause:
            for (int i = 0; i < Pauses && line_.gate.load(std::memory_order_acquire) == seen; i += PausesPerLook)
                for (int k = 0; k < PausesPerLook; k++) _mm_pause();
            break;
        }
    }

    void TakePlacement()
    {
        AcquireSRWLockShared(&placementLock_);
        SetThreadSelectedCpuSets(GetCurrentThread(), placement_.empty() ? nullptr : placement_.data(), static_cast<ULONG>(placement_.size()));
        ReleaseSRWLockShared(&placementLock_);
    }

    Line line_;

    // read by helpers that are awake, written once or twice a frame
    alignas(64) std::atomic<uint32_t> awakeFrame_{ 0 };      // number of the running frame if helpers stay awake in it, else 0
    std::atomic<uint32_t> placementVersion_{ 0 };
    std::atomic<uint32_t> wakeCount_{ 0 };      // the address helpers sleep on
    std::atomic<int> asleep_{ 0 };

    // the caller's
    alignas(64) std::atomic<bool> busy_{ false };       // a loop is running: a second one, nested or from elsewhere, runs alone
    std::atomic<bool> closed_{ false };
    std::atomic<bool> usedInFrame_{ false };
    std::atomic<int> helpers_{ 0 };
    uint64_t number_ = 0;                       // of the last loop (busy_)
    uint64_t firstLoopDelay_ = 0, frameStart_ = 0;
    std::atomic<DWORD> gameThread_{ 0 };
    uint32_t frameNumber_ = 0;
    int framesUnused_ = FramesRemembered + 1;
    bool resting_ = false;
    std::atomic<uint64_t> loops_{ 0 }, helped_{ 0 }, wakes_{ 0 };

    int planned_ = 0;
    WaitKind wait_ = WaitKind::Pause;
    double ticksPerUs_ = 1;
    RecordFn record_ = nullptr;
    NameFn nameThread_ = nullptr;
    SRWLOCK placementLock_ = SRWLOCK_INIT;
    std::vector<ULONG> placement_;
};
}   // namespace frameteam

#pragma warning(pop)
