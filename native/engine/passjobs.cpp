// See passjobs.h. Addresses are rvas of client.dll, Dec 2026 build.
#define NOMINMAX
#include "passjobs.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include "patch.h"

namespace passjobs
{
namespace
{
const enginepatch::FunctionSite ParallelProcess = { 0x1A51B0, 550, 0x3600C39D62D574F6 };
// What the processors hand to ParallelProcess is proved by the functions they name and by the three calls (docs/engine-frame.md, 11).
const enginepatch::FunctionSite ProcessorLoop = { 0x19BB00, 118, 0xD8B0ED2BB4C0F0DD };    // the engine's own per-thread loop: the layout this file mirrors
const enginepatch::FunctionSite BoneBegin = { 0x1A4390, 17, 0xB0A842E677CE3E66 };         // IMDLCache::BeginLock through the global (datacache slot 26)
const enginepatch::FunctionSite BoneEnd = { 0x1A41F0, 17, 0x900A42B767649097 };           // IMDLCache::EndLock (slot 27)
const enginepatch::FunctionSite ShadowWorker = { 0x223400, 55, 0xB3F99DE4D2ABA8C4 };      // IClientRenderable::SetupBones(NULL, -1, -1, curtime); no begin, no end
constexpr size_t CallSites[] = { 0x1A762B, 0x21C210, 0x21C282 };                          // every caller of ParallelProcess

// The model cache's frame lock is a record per thread, taken from four the section made when it was built
// (datacache.dll CDataCacheSection constructor, 5468 to 5594, "cmp esi,4"); the four are shared by every
// thread of the process. A thread with no record that enters BeginFrameLocking (6200) finds the list empty,
// ThreadSleep(1)s and tries again (62B8) until another thread ends its lock; nothing fails. The game thread
// already holds a record during the threaded pass (client 208A18 locks, 208B61 calls ThreadedBoneSetup,
// 208C87 unlocks), so its begin only counts. A pass therefore submits at most three helper jobs (RunPass),
// and passes run one at a time on the game thread: four records at most come from a pass, the caller's
// among them. A record another thread holds (the render thread, say) can still make one helper wait.
constexpr int MaxParticipants = 4;

struct Pass
{
    const Processor* processor;
    void** items;
    uint64_t count;
    std::atomic<uint64_t> next{ 0 };
};

// One thread's share, in the order of the engine's loop (client.dll 19BB00): a thread that finds
// nothing left does not call begin and end; otherwise begin comes first and only then does it
// claim an item, so a thread held up in begin (the frame lock) never sits on an item the others
// could run. Items are taken one at a time until none is left.
void RunShare(void* ctx)
{
    Pass& pass = *static_cast<Pass*>(ctx);
    if (pass.next.load(std::memory_order_relaxed) >= pass.count) return;
    if (pass.processor->begin) pass.processor->begin();
    for (uint64_t i; (i = pass.next.fetch_add(1, std::memory_order_relaxed)) < pass.count;)
        pass.processor->work(&pass.items[i]);
    if (pass.processor->end) pass.processor->end();
}

const G64Core* g_core;
int g_workers;
unsigned char* g_site;                  // where the hook sits, null when not installed
unsigned char g_original[5];
uint64_t g_passes, g_items, g_jobs;     // game thread only

// The replacement. Same arguments as the engine's: processor, items, count, thread limit, pool (unused).
void ParallelProcessHook(const Processor* processor, void** items, uint32_t count, int maxThreads, void*)
{
    RunPass(*g_core, g_workers, *processor, items, count, maxThreads);
}
}   // namespace

void RunPass(const G64Core& core, int workers, const Processor& processor, void** items, uint32_t count, int maxThreads)
{
    if (!count) return;
    Pass pass{ &processor, items, count };
    const int jobs = std::max(0, std::min({ static_cast<int>(count) - 1, workers, maxThreads, MaxParticipants - 1 }));
    G64Counter done{};
    for (int i = 0; i < jobs; i++) core.Submit(RunShare, &pass, G64_FRAME, &done);
    RunShare(&pass);                        // the calling thread takes a share too
    core.Wait(&done, G64_FRAME);
    g_passes++;
    g_items += count;
    g_jobs += static_cast<uint64_t>(jobs);
}

const char* CheckSites(const unsigned char* client)
{
    if (!client) return "client.dll is not loaded";
    if (!enginepatch::MatchesBuild(client, ParallelProcess)) return "ParallelProcess differs from the known build (or is already hooked)";
    for (const enginepatch::FunctionSite* f : { &ProcessorLoop, &BoneBegin, &BoneEnd, &ShadowWorker })
        if (!enginepatch::MatchesBuild(client, *f)) return "a function the passes run (loop, begin, end or shadow worker) differs from the known build";
    for (size_t site : CallSites)
        if (!enginepatch::CallsFunction(client, site, ParallelProcess.rva)) return "a caller of ParallelProcess is not where it was";
    return nullptr;
}

const char* Install(unsigned char* client, const G64Core* core)
{
    if (g_site) return "already installed";
    if (const char* why = CheckSites(client)) return why;
    if (!core || core->size < offsetof(G64Core, Wait) + sizeof core->Wait) return "the shared core has no job scheduler";
    unsigned char* stub = enginepatch::AllocateNear(client, enginepatch::AbsoluteJumpSize);
    if (!stub) return "no memory near client.dll";

    g_core = core;
    g_workers = core->Workers();
    enginepatch::WriteAbsoluteJump(stub, reinterpret_cast<const void*>(&ParallelProcessHook));
    unsigned char* site = client + ParallelProcess.rva;
    memcpy(g_original, site, sizeof g_original);
    unsigned char jmp[5] = { 0xE9 };
    const int rel = static_cast<int>(stub - (site + sizeof jmp));
    memcpy(jmp + 1, &rel, sizeof rel);
    if (!enginepatch::WriteCode(site, jmp, sizeof jmp))
    {
        VirtualFree(stub, 0, MEM_RELEASE);      // nothing jumps to it yet
        return "could not write the hook";
    }
    g_site = site;
    return nullptr;
}

void Remove()
{
    if (!g_site) return;
    enginepatch::WriteCode(g_site, g_original, sizeof g_original);
    g_site = nullptr;
}

Stats ReadStats() { return { g_passes, g_items, g_jobs }; }
}
