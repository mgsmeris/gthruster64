// See renderwait.h. Addresses are rvas of the Dec 2026 builds (docs/engine-frame.md, 5).
#include "renderwait.h"
#include <intrin.h>
#include "frame.h"
#include "patch.h"

namespace renderwait
{
namespace
{
constexpr size_t RvaPoolVtable = 0x37268, SlotYieldWaitJobs = 11;   // vstdlib.dll: CThreadPool, slot 0x58
const enginepatch::FunctionSite YieldWaitJobs = { 0x89F0, 188, 0xEAEB143D3439213D };
const enginepatch::FunctionSite YieldWaitEvents = { 0x87B0, 565, 0xBAF4C3AC10B3812B };    // slot 0x60, which YieldWaitJobs calls
const enginepatch::FunctionSite EndFrameFn = { 0x1ACE0, 1792, 0x56E75026AD0AA91D };       // materialsystem.dll
const enginepatch::FunctionSite QueueFlushFn = { 0x1C820, 236, 0x9EB1A62F7AAD0D0D };
const enginepatch::FunctionSite HostRunFrameFn = { 0x1CC720, 3715, 0xC6C25D1D1B5E38FC };  // engine.dll
constexpr double WaitBudgetMs = 4.0;    // the idle work's time if the render thread takes that long; TakeBack ends it earlier

using YieldWaitFn = int (*)(void* pool, void** jobs, int count, bool waitAll, unsigned timeout);

// A place that waits: where its function is in memory and how many bytes it spans.
struct Place
{
    const unsigned char* begin;
    size_t size;
};

YieldWaitFn g_original;
void** g_slot;                          // where the hook sits, null when not installed
Place g_places[3];                      // indexed by the bit of the Site (EndFrame 0, QueueFlush 1, AsyncServer 2); begin null when not enabled
DWORD g_gameThread;
uint64_t g_waitsAt[3], g_offersAt[3];   // game thread only

int PlaceOf(const unsigned char* caller)
{
    for (int i = 0; i < 3; i++)
        if (g_places[i].begin && caller >= g_places[i].begin && caller < g_places[i].begin + g_places[i].size) return i;
    return -1;
}

__declspec(noinline) int YieldWaitHook(void* pool, void** jobs, int count, bool waitAll, unsigned timeout)
{
    // Other threads go straight through without reading the frame loop's state, which the game thread owns.
    if (GetCurrentThreadId() != g_gameThread) return g_original(pool, jobs, count, waitAll, timeout);
    const auto caller = static_cast<const unsigned char*>(_ReturnAddress());
    engineframe::IdleWindow* window = engineframe::Idle();
    const int place = window ? PlaceOf(caller) : -1;
    if (place < 0) return g_original(pool, jobs, count, waitAll, timeout);
    g_waitsAt[place]++;
    const uint64_t before = window->Offers();
    const int result = window->Around(WaitBudgetMs, [&] { return g_original(pool, jobs, count, waitAll, timeout); });
    g_offersAt[place] += window->Offers() - before;
    return result;
}
}   // namespace

const char* CheckSites(const unsigned char* vstdlib, const unsigned char* materialsystem, const unsigned char* engine,
                       const void* pool, unsigned sites)
{
    if (!vstdlib || !materialsystem || !pool) return "vstdlib.dll, materialsystem.dll or the thread pool is not there";
    if (!sites) return "no place to hook";
    if (!enginepatch::MatchesBuild(vstdlib, YieldWaitJobs) || !enginepatch::MatchesBuild(vstdlib, YieldWaitEvents))
        return "the thread pool's YieldWait differs from the known build";
    if ((sites & EndFrame) && !enginepatch::MatchesBuild(materialsystem, EndFrameFn)) return "CMaterialSystem::EndFrame differs from the known build";
    if ((sites & QueueFlush) && !enginepatch::MatchesBuild(materialsystem, QueueFlushFn)) return "the render queue's flush differs from the known build";
    if ((sites & AsyncServer) && (!engine || !enginepatch::MatchesBuild(engine, HostRunFrameFn))) return "_Host_RunFrame differs from the known build";
    const auto vtable = *static_cast<void* const* const*>(pool);
    if (reinterpret_cast<const unsigned char*>(vtable) != vstdlib + RvaPoolVtable) return "the thread pool is not vstdlib's CThreadPool";
    if (vtable[SlotYieldWaitJobs] != vstdlib + YieldWaitJobs.rva) return "the thread pool's YieldWait slot is not the known function (or is already hooked)";
    return nullptr;
}

const char* Install(unsigned char* vstdlib, unsigned char* materialsystem, unsigned char* engine, void* pool, DWORD gameThread, unsigned sites)
{
    if (g_slot) return "already installed";
    if (!engineframe::Idle()) return "needs the engine frame";
    if (const char* why = CheckSites(vstdlib, materialsystem, engine, pool, sites)) return why;

    void** slot = *static_cast<void***>(pool) + SlotYieldWaitJobs;
    g_original = reinterpret_cast<YieldWaitFn>(*slot);
    g_places[0] = (sites & EndFrame) ? Place{ materialsystem + EndFrameFn.rva, EndFrameFn.size } : Place{};
    g_places[1] = (sites & QueueFlush) ? Place{ materialsystem + QueueFlushFn.rva, QueueFlushFn.size } : Place{};
    g_places[2] = (sites & AsyncServer) ? Place{ engine + HostRunFrameFn.rva, HostRunFrameFn.size } : Place{};
    g_gameThread = gameThread;
    void* hook = reinterpret_cast<void*>(&YieldWaitHook);
    if (!enginepatch::WriteCode(slot, &hook, sizeof hook)) return "could not write the thread pool's vtable";
    g_slot = slot;
    return nullptr;
}

void Remove()
{
    if (!g_slot) return;
    void* original = reinterpret_cast<void*>(g_original);
    enginepatch::WriteCode(g_slot, &original, sizeof original);
    g_slot = nullptr;
    for (Place& p : g_places) p = {};
}

Stats ReadStats()
{
    Stats s{};
    for (int i = 0; i < 3; i++)
    {
        s.waitsAt[i] = g_waitsAt[i]; s.offersAt[i] = g_offersAt[i];
        s.waits += g_waitsAt[i]; s.offers += g_offersAt[i];
    }
    return s;
}
}
