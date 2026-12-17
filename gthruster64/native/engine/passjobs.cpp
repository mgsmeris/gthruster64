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
constexpr int MaxJobsPerPass = 32;

struct Pass
{
    const Processor* processor;
    void** items;
    uint64_t count;
    std::atomic<uint64_t> next{ 0 };
};

// One thread's share: items taken one at a time until none is left. A thread that finds nothing
// does not call begin and end, as in the engine.
void RunShare(void* ctx)
{
    Pass& pass = *static_cast<Pass*>(ctx);
    uint64_t i = pass.next.fetch_add(1, std::memory_order_relaxed);
    if (i >= pass.count) return;
    if (pass.processor->begin) pass.processor->begin();
    do pass.processor->work(&pass.items[i]);
    while ((i = pass.next.fetch_add(1, std::memory_order_relaxed)) < pass.count);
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
    const int jobs = std::max(0, std::min({ static_cast<int>(count) - 1, workers, maxThreads, MaxJobsPerPass }));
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
    if (!enginepatch::WriteCode(site, jmp, sizeof jmp)) return "could not write the hook";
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
