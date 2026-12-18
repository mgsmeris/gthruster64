// Collector steps on a worker while the game thread sleeps in the engine's frame limiter
// (docs/lua-stability-plan.md, step 3; option gc_worker, off by default).
//
// The wait. CEngine::Frame (engine.dll rva 22BF70) sleeps until the next frame is due, through
// its import of tier0!ThreadSleep, called at two places (22C194 and 22C1A7, return addresses
// 22C19A and 22C1AD). ThreadSleep ends in kernel32!Sleep, a wait that is not alertable: until it
// returns the game thread runs nothing, no window message and no callback. The only frames above
// it are CEngine::Frame and the engine's main loop (return address 22B561), so no C++ code is
// holding a pointer to a Lua value either. The import slot is replaced; every other call through
// it, and a limiter called from anywhere else, goes straight to ThreadSleep.
//
// The handover. The game thread offers the state right before the sleep and takes it back right
// after, before anything else runs. g_turn says whose it is:
//   Game -> Offered            game thread, when the VM says it is outside Lua (gmod_gcoff_ready)
//   Offered -> Worker          worker, compare-and-swap
//   Offered -> Game            game thread after the sleep, compare-and-swap: the worker was late
//   Worker -> Game             worker, after the step it is in, when asked (g_stop), at its
//                              deadline (the end of the sleep) or when out of work
// After the sleep the game thread waits for Game, so at most for one step of the worker.
#pragma once
#include <windows.h>
#include <intrin.h>
#include <atomic>
#include <cstdint>
#include <cstring>

struct lua_State;

namespace gcworker
{
struct Vm { lua_State* (*state)(); int (*ready)(lua_State*); int (*step)(lua_State*); };
enum Turn : int { Game, Offered, Worker };

inline Vm g_vm;
inline std::atomic<int> g_turn{ Game };
inline std::atomic<bool> g_stop{ false }, g_quit{ false };
inline lua_State* g_L;              // valid while the turn is not Game
inline uint64_t g_deadline;         // TSC
inline double g_ticksPerMs;
inline HANDLE g_wake, g_thread;
inline bool g_jobMode;             // turns run as scheduler jobs (RunTurn), no thread of our own
// Game thread only, except the worker's two, which it writes while it has the turn.
inline uint64_t g_offers, g_missed, g_steps, g_workTicks, g_waitWorst, g_waitTotal;

// One turn of the worker, on whichever thread takes it: the dedicated thread below, or a job of
// the core scheduler (engineframe, option engine_frame). Returns at once when the state was not
// offered (the offer was taken back before this ran).
inline void RunTurn()
{
    int want = Offered;
    if (!g_turn.compare_exchange_strong(want, Worker, std::memory_order_acq_rel)) return;
    const uint64_t t0 = __rdtsc();
    bool more = true;
    while (more && !g_stop.load(std::memory_order_acquire) && __rdtsc() < g_deadline)
    {
        more = g_vm.step(g_L) != 0;
        g_steps++;
    }
    g_workTicks += __rdtsc() - t0;
    g_turn.store(Game, std::memory_order_release);
}

inline DWORD WINAPI Main(LPVOID)
{
    for (;;)
    {
        WaitForSingleObject(g_wake, INFINITE);
        if (g_quit.load()) return 0;
        RunTurn();
    }
}

// Game thread, outside Lua. ms: how long the wait will last.
inline bool Offer(double ms)
{
    lua_State* L = g_thread || g_jobMode ? g_vm.state() : nullptr;
    if (!L || !g_vm.ready(L)) return false;
    g_L = L;
    g_stop.store(false, std::memory_order_relaxed);
    g_deadline = __rdtsc() + static_cast<uint64_t>(ms * g_ticksPerMs);
    g_turn.store(Offered, std::memory_order_release);
    if (g_thread) SetEvent(g_wake);
    g_offers++;
    return true;
}

// Game thread, after an Offer that returned true, before it does anything else.
inline void TakeBack()
{
    int want = Offered;
    if (g_turn.compare_exchange_strong(want, Game, std::memory_order_acq_rel)) { g_missed++; return; }
    const uint64_t t0 = __rdtsc();
    g_stop.store(true, std::memory_order_release);
    for (int i = 0; g_turn.load(std::memory_order_acquire) != Game; i++)
        if (i < 4000) YieldProcessor(); else SwitchToThread();
    const uint64_t t = __rdtsc() - t0;
    g_waitTotal += t;
    if (t > g_waitWorst) g_waitWorst = t;
}

// The thread about to enter the offered state (a lua_pcall into it), inside a wait that offered it:
// the turn comes back before Lua runs. The engine's wait for a pool job can run queued pool jobs on
// the game thread (engine/renderwait.h). Nothing happens when the state is the game thread's; the
// wait's own TakeBack afterwards then finds it so.
inline void Reclaim()
{
    if (g_turn.load(std::memory_order_acquire) != Game) TakeBack();
}

inline bool Start(const Vm& vm, double ticksPerMs)
{
    if (g_thread) return true;
    g_vm = vm; g_ticksPerMs = ticksPerMs; g_quit = false;
    if (!g_wake) g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_thread = g_wake ? CreateThread(nullptr, 0, Main, nullptr, 0, nullptr) : nullptr;
    // above the game thread: a worker that lost its core in a step would keep the game waiting
    if (g_thread) SetThreadPriority(g_thread, THREAD_PRIORITY_HIGHEST);
    return g_thread != nullptr;
}

// Like Start, but without a thread: the caller runs RunTurn as a job after every Offer that
// returned true, and waits for that job before the next Offer.
inline void StartAsJob(const Vm& vm, double ticksPerMs)
{
    g_vm = vm; g_ticksPerMs = ticksPerMs; g_jobMode = true;
}

// Game thread, not between Offer and TakeBack.
inline void Stop()
{
    g_jobMode = false;
    if (!g_thread) return;
    g_quit = true;
    SetEvent(g_wake);
    WaitForSingleObject(g_thread, INFINITE);
    CloseHandle(g_thread);
    g_thread = nullptr;
}

// ---- engine.dll -----------------------------------------------------------------------------
constexpr size_t RvaSleepSlot = 0x398C90, RvaFrame = 0x22BF70, RvaRet1 = 0x22C19A, RvaRet2 = 0x22C1AD,
                 RvaLoopRet = 0x22B561;
// CEngine::Frame up to its frame size; the two sleeps with the code between; the main loop's call
inline const unsigned char FrameCode[] = { 0x48, 0x89, 0x5C, 0x24, 0x20, 0x57, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00 };
inline const unsigned char SleepCode[] = { 0x3B, 0xCF, 0x7E, 0x0D, 0x8B, 0xCF, 0xFF, 0x15, 0xF6, 0xCA, 0x16, 0x00, 0xE9, 0x51, 0xFE, 0xFF, 0xFF,
                                           0x85, 0xC9, 0x0F, 0x8E, 0x49, 0xFE, 0xFF, 0xFF, 0xFF, 0x15, 0xE3, 0xCA, 0x16, 0x00, 0xE9 };
constexpr size_t RvaSleepCode = 0x22C18E;
inline const unsigned char LoopCode[] = { 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x28 };
constexpr size_t RvaLoopCode = 0x22B55B;
// From the slot holding our return address to CEngine::Frame's: that slot, the frame, pushed rdi
constexpr size_t FrameRetOffset = 8 + 0x80 + 8;

using SleepFn = void (*)(unsigned);
inline SleepFn g_sleep;
inline unsigned char* g_engine;
inline DWORD g_tid;                 // the game thread

__declspec(noinline) inline void SleepHook(unsigned ms)
{
    char* at = static_cast<char*>(_AddressOfReturnAddress());
    const auto ret = *reinterpret_cast<unsigned char**>(at);
    const bool limiter = (ret == g_engine + RvaRet1 || ret == g_engine + RvaRet2) && ms > 0 &&
                         GetCurrentThreadId() == g_tid &&
                         *reinterpret_cast<unsigned char**>(at + FrameRetOffset) == g_engine + RvaLoopRet;
    const bool offered = limiter && Offer(ms);
    g_sleep(ms);
    if (offered) TakeBack();
}

// nullptr when the sites are the known build, else why not. sleep: tier0!ThreadSleep.
inline const char* CheckSite(const unsigned char* engine, const void* sleep)
{
    if (memcmp(engine + RvaFrame, FrameCode, sizeof FrameCode)) return "CEngine::Frame differs from the known build";
    if (memcmp(engine + RvaSleepCode, SleepCode, sizeof SleepCode)) return "the frame limiter differs from the known build";
    if (memcmp(engine + RvaLoopCode, LoopCode, sizeof LoopCode)) return "the main loop differs from the known build";
    if (!sleep || *reinterpret_cast<void* const*>(engine + RvaSleepSlot) != sleep) return "the ThreadSleep import is not tier0's (or is already hooked)";
    return nullptr;
}

inline bool WriteSlot(unsigned char* engine, void* fn)
{
    auto slot = reinterpret_cast<void* volatile*>(engine + RvaSleepSlot);
    DWORD old;
    if (!VirtualProtect(const_cast<void**>(slot), 8, PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(slot, fn);
    VirtualProtect(const_cast<void**>(slot), 8, old, &old);
    return true;
}

// Game thread, after Start.
inline bool Hook(unsigned char* engine, void* sleep)
{
    g_engine = engine; g_sleep = reinterpret_cast<SleepFn>(sleep); g_tid = GetCurrentThreadId();
    return WriteSlot(engine, reinterpret_cast<void*>(&SleepHook));
}
inline bool Unhook() { return WriteSlot(g_engine, reinterpret_cast<void*>(g_sleep)); }
}
