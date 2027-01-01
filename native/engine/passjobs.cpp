// See passjobs.h. Addresses are rvas of client.dll (bones, particles) and server.dll (queries), Dec 2026 builds.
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

// CParticleMgr's simulation (298FC0): one list, no begin, no end.
const enginepatch::FunctionSite ParticlePass = { 0x297AC0, 550, 0x26C4FB348588FFE9 };
const enginepatch::FunctionSite ParticleLoop = { 0x294070, 118, 0x687CBFA519C194B1 };     // as 19BB00, for 16-byte items
const enginepatch::FunctionSite ParticleWorker = { 0x296880, 157, 0x622D3363C44B09E6 };   // asks for no thread index and no pool
constexpr size_t ParticleCall = 0x29935E;                                                 // the only caller

// ProcessQueryCacheUpdate (server.dll 42B600): eight items of 256 buckets each, with the model cache's frame lock as begin and end.
const enginepatch::FunctionSite QueryPass = { 0x42B3D0, 550, 0xACF355E940D06E1A };
const enginepatch::FunctionSite QueryLoop = { 0x42AE20, 118, 0x0F409AAF154FFAFD };        // for 24-byte items
const enginepatch::FunctionSite QueryWorker = { 0x42B280, 330, 0x57551AC2C9BB319A };
constexpr size_t QueryCall = 0x42B90D;                                                    // the only caller

// The model cache's frame lock is a record per thread, taken from four the section made when it was built
// (datacache.dll CDataCacheSection constructor, 5468 to 5594, "cmp esi,4"); the four are shared by every
// thread of the process. A thread with no record that enters BeginFrameLocking (6200) finds the list empty,
// ThreadSleep(1)s and tries again (62B8) until another thread ends its lock; nothing fails. The game thread
// already holds a record during the threaded pass (client 208A18 locks, 208B61 calls ThreadedBoneSetup,
// 208C87 unlocks), so its begin only counts. A pass therefore submits at most three helper jobs (FrameLockThreads),
// and passes run one at a time on the game thread: four records at most come from a pass, the caller's
// among them. A record another thread holds (the render thread, say) can still make one helper wait.
// Our own datacache.dll only counts there; with it the bone passes may use more threads (BonePassThreads).

struct Pass
{
    const Processor* processor;
    char* items;
    size_t stride;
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
        pass.processor->work(pass.items + i * pass.stride);
    if (pass.processor->end) pass.processor->end();
}

// The same share on the core's frame helpers, which hand the items out themselves.
void BeginShare(void* ctx, int) { if (const Processor& p = *static_cast<Pass*>(ctx)->processor; p.begin) p.begin(); }
void EndShare(void* ctx, int) { if (const Processor& p = *static_cast<Pass*>(ctx)->processor; p.end) p.end(); }
void RunItems(void* ctx, uint32_t from, uint32_t to, int)
{
    const Pass& pass = *static_cast<Pass*>(ctx);
    for (uint32_t i = from; i < to; i++) pass.processor->work(pass.items + i * pass.stride);
}

const G64Core* g_core;
int g_workers;

// One replaced ParallelProcess. The figures belong to the thread that runs the passes: the game thread for the client's, the server
// frame's thread for the server's.
struct Hook
{
    unsigned char* site = nullptr;      // null when not installed
    unsigned char original[5] = {};
    Stats stats = {};
};
Hook g_hooks[PassKinds];
int g_threads[PassKinds] = { FrameLockThreads, FrameLockThreads, FrameLockThreads };

// A thread beyond the first four is worth its wake only with two items to do.
int HelperJobs(uint32_t count, int workers, int maxThreads, int threads)
{
    constexpr uint32_t ItemsPerExtraThread = 2;
    const int worthwhile = std::max(FrameLockThreads, static_cast<int>(count / ItemsPerExtraThread));
    return std::max(0, std::min({ static_cast<int>(count) - 1, workers, maxThreads, std::min(threads, worthwhile) - 1 }));
}

// A loop of the frame helpers wakes a sleeping one only after the caller's first item, and a single item (a large particle effect) can take
// longer than the rest of the pass. The job workers are woken before the caller begins.
bool HelpersAwake(const G64Core& core, int wanted)
{
    if (!G64HasTeam(&core)) return false;
    G64TeamStats team;
    core.TeamRead(&team);
    return team.helpers - team.asleep >= wanted;
}

// The replacement. Same arguments as the engine's: processor, items, count, thread limit, pool (unused).
template <PassKind Kind, size_t Stride>
void ParallelProcessHook(const Processor* processor, void* items, uint32_t count, int maxThreads, void*)
{
    if (!count) return;
    Stats& stats = g_hooks[Kind].stats;
    LARGE_INTEGER start, end;
    QueryPerformanceCounter(&start);
    stats.jobs += static_cast<uint64_t>(RunPass(*g_core, g_workers, *processor, items, Stride, count, maxThreads, g_threads[Kind], Kind != Queries));
    QueryPerformanceCounter(&end);
    stats.passes++;
    stats.items += count;
    stats.ticks += static_cast<uint64_t>(end.QuadPart - start.QuadPart);
}

const char* InstallHook(unsigned char* module, const G64Core* core, PassKind kind, size_t rva, const void* replacement)
{
    if (!core || core->size < offsetof(G64Core, Wait) + sizeof core->Wait) return "the shared core has no job scheduler";
    unsigned char* stub = enginepatch::AllocateNear(module, enginepatch::AbsoluteJumpSize);
    if (!stub) return "no memory near the module";

    g_core = core;
    g_workers = core->Workers();
    enginepatch::WriteAbsoluteJump(stub, replacement);
    Hook& hook = g_hooks[kind];
    unsigned char* site = module + rva;
    memcpy(hook.original, site, sizeof hook.original);
    const enginepatch::Rel32Instruction jump = enginepatch::Rel32(0xE9, site, stub);
    if (!enginepatch::WriteCode(site, jump.bytes, sizeof jump.bytes))
    {
        VirtualFree(stub, 0, MEM_RELEASE);      // nothing jumps to it yet
        return "could not write the hook";
    }
    hook.site = site;
    return nullptr;
}

const char* CheckPass(const unsigned char* module, const enginepatch::FunctionSite& pass, const enginepatch::FunctionSite& loop,
                      const enginepatch::FunctionSite& worker, size_t call)
{
    if (!enginepatch::MatchesBuild(module, pass)) return "ParallelProcess differs from the known build (or is already hooked)";
    if (!enginepatch::MatchesBuild(module, loop) || !enginepatch::MatchesBuild(module, worker)) return "the pass's loop or worker differs from the known build";
    return enginepatch::CallsFunction(module, call, pass.rva) ? nullptr : "the caller of ParallelProcess is not where it was";
}
}   // namespace

int RunPass(const G64Core& core, int workers, const Processor& processor, void* items, size_t stride, uint32_t count, int maxThreads, int threads, bool onGameThread)
{
    if (!count) return 0;
    Pass pass{ &processor, static_cast<char*>(items), stride, count };
    const int jobs = HelperJobs(count, workers, maxThreads, threads);
    if (onGameThread && jobs && HelpersAwake(core, jobs))
    {
        const G64Loop loop{ RunItems, BeginShare, EndShare, &pass, count, 1, jobs + 1, -1 };
        return core.TeamRun(&loop);
    }
    G64Counter done{};
    for (int i = 0; i < jobs; i++) core.Submit(RunShare, &pass, G64_FRAME, &done);
    RunShare(&pass);                        // the calling thread takes a share too
    core.Wait(&done, G64_FRAME);
    return jobs;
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

const char* CheckParticleSites(const unsigned char* client)
{
    return client ? CheckPass(client, ParticlePass, ParticleLoop, ParticleWorker, ParticleCall) : "client.dll is not loaded";
}

const char* CheckQuerySites(const unsigned char* server)
{
    return server ? CheckPass(server, QueryPass, QueryLoop, QueryWorker, QueryCall) : "server.dll is not loaded";
}

const char* Install(unsigned char* client, const G64Core* core, int threads)
{
    if (g_hooks[Bones].site) return "already installed";
    if (const char* why = CheckSites(client)) return why;
    g_threads[Bones] = threads;
    return InstallHook(client, core, Bones, ParallelProcess.rva, reinterpret_cast<const void*>(&ParallelProcessHook<Bones, 8>));
}

const char* InstallParticles(unsigned char* client, const G64Core* core)
{
    if (g_hooks[Particles].site) return "already installed";
    if (const char* why = CheckParticleSites(client)) return why;
    return InstallHook(client, core, Particles, ParticlePass.rva, reinterpret_cast<const void*>(&ParallelProcessHook<Particles, 16>));
}

const char* InstallQueries(unsigned char* server, const G64Core* core)
{
    if (g_hooks[Queries].site) return "already installed";
    if (const char* why = CheckQuerySites(server)) return why;
    return InstallHook(server, core, Queries, QueryPass.rva, reinterpret_cast<const void*>(&ParallelProcessHook<Queries, 24>));
}

void Remove(PassKind kind)
{
    Hook& hook = g_hooks[kind];
    if (!hook.site) return;
    enginepatch::WriteCode(hook.site, hook.original, sizeof hook.original);
    hook.site = nullptr;
}

Stats ReadStats(PassKind kind) { return g_hooks[kind].stats; }
}
