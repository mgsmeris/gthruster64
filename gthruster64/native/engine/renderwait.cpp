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
const enginepatch::FunctionSite EndFrame = { 0x1ACE0, 1792, 0x56E75026AD0AA91D };   // materialsystem.dll
constexpr double WaitBudgetMs = 4.0;    // the idle work's time if the render thread takes that long; TakeBack ends it earlier

using YieldWaitFn = int (*)(void* pool, void** jobs, int count, bool waitAll, unsigned timeout);

YieldWaitFn g_original;
void** g_slot;                          // where the hook sits, null when not installed
const unsigned char* g_endFrame;
DWORD g_gameThread;
uint64_t g_waits, g_offers;             // game thread only

__declspec(noinline) int YieldWaitHook(void* pool, void** jobs, int count, bool waitAll, unsigned timeout)
{
    const auto caller = static_cast<const unsigned char*>(_ReturnAddress());
    engineframe::IdleWindow* window = engineframe::Idle();
    if (!window || caller < g_endFrame || caller >= g_endFrame + EndFrame.size || GetCurrentThreadId() != g_gameThread)
        return g_original(pool, jobs, count, waitAll, timeout);
    g_waits++;
    const uint64_t before = window->Offers();
    const int result = window->Around(WaitBudgetMs, [&] { return g_original(pool, jobs, count, waitAll, timeout); });
    g_offers += window->Offers() - before;
    return result;
}
}   // namespace

const char* CheckSites(const unsigned char* vstdlib, const unsigned char* materialsystem, const void* pool)
{
    if (!vstdlib || !materialsystem || !pool) return "vstdlib.dll, materialsystem.dll or the thread pool is not there";
    if (!enginepatch::MatchesBuild(vstdlib, YieldWaitJobs)) return "the thread pool's YieldWait differs from the known build";
    if (!enginepatch::MatchesBuild(materialsystem, EndFrame)) return "CMaterialSystem::EndFrame differs from the known build";
    const auto vtable = *static_cast<void* const* const*>(pool);
    if (reinterpret_cast<const unsigned char*>(vtable) != vstdlib + RvaPoolVtable) return "the thread pool is not vstdlib's CThreadPool";
    if (vtable[SlotYieldWaitJobs] != vstdlib + YieldWaitJobs.rva) return "the thread pool's YieldWait slot is not the known function (or is already hooked)";
    return nullptr;
}

const char* Install(unsigned char* vstdlib, unsigned char* materialsystem, void* pool, DWORD gameThread)
{
    if (g_slot) return "already installed";
    if (!engineframe::Idle()) return "needs the engine frame";
    if (const char* why = CheckSites(vstdlib, materialsystem, pool)) return why;

    void** slot = *static_cast<void***>(pool) + SlotYieldWaitJobs;
    g_original = reinterpret_cast<YieldWaitFn>(*slot);
    g_endFrame = materialsystem + EndFrame.rva;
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
}

Stats ReadStats() { return { g_waits, g_offers }; }
}
