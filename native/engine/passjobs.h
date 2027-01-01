// The client's parallel passes as jobs of the core scheduler (option pass_jobs; docs/engine-frame.md, 6).
//
// client.dll rva 1A51B0 is ParallelProcess<C_BaseAnimating*>: it runs a CParallelProcessor over an
// array of pointers on the engine's thread pool, with the calling thread taking part, and returns
// when every item is done. Three passes call it, all bone setup:
//   1A7560  C_BaseAnimating::ThreadedBoneSetup        (string "C_BaseAnimating::ThreadedBoneSetup")
//   21BD90  CClientShadowMgr::ComputeShadowTextures    ("NPCShadowBoneSetups", "NonNPCShadowBoneSetups")
// The replacement keeps the contract: the items go to frame-priority jobs of the core scheduler,
// the game thread takes a share as well, and the function returns only when all are done, so the
// caller reads the results after the join. The processor's own begin and end callbacks bracket
// each thread's share, as in the engine's loop (client.dll rva 19BB00). A job never enters Lua
// itself: the work function (the bone worker, bones.h) decides per entity, as it does on the
// engine's threads.
//
// Two more instances of the same template are replaced by their own switch (particle_jobs). Each creates, sets and closes a kernel
// event per helper job, which costs more than the work of a short list:
//   client 297AC0  the particle manager's simulation (298FC0); items of 16 bytes: the effect, and whether only its box is wanted
//   server 42B3D0  ProcessQueryCacheUpdate (42B600); items of 24 bytes: a range of buckets and a list of what was updated
#pragma once
#include <cstddef>
#include <cstdint>
#include "../core/g64core.h"

namespace passjobs
{
// CParallelProcessor as the engine lays it out (offsets 0, 8, 10h).
struct Processor
{
    void (*work)(void* item);
    void (*begin)();            // may be null
    void (*end)();              // may be null
};

// The threads of a pass, the calling one among them: as many as the game's datacache.dll has frame locks (passjobs.cpp), or, for the
// bone passes alone, more with our datacache.dll and with box corners that no longer come from a shared ring (boxcorners.h).
constexpr int FrameLockThreads = 4, BonePassThreads = 8;

// The replacement's contract, for any thread count: runs every item once and returns how many helper jobs it submitted, or how many frame helpers came.
// workers: threads the scheduler has besides the caller. stride: bytes from one item to the next. maxThreads: the caller's limit for
// the helpers. onGameThread: the pass runs on the thread that runs the frames, so the frame helpers (core TeamRun) may share it; when fewer
// of them are awake than the pass wants, it goes to the job workers.
int RunPass(const G64Core& core, int workers, const Processor& processor, void* items, size_t stride, uint32_t count, int maxThreads,
            int threads = FrameLockThreads, bool onGameThread = false);

enum PassKind { Bones, Particles, Queries, PassKinds };

struct Stats
{
    uint64_t passes, items, jobs;
    uint64_t ticks;             // of QueryPerformanceCounter, from the call to the return
};

// nullptr when the function is the known build, else why not.
const char* CheckSites(const unsigned char* client);
const char* CheckParticleSites(const unsigned char* client);
const char* CheckQuerySites(const unsigned char* server);

// Game thread, between frames. core must outlive the hook.
const char* Install(unsigned char* client, const G64Core* core, int threads = FrameLockThreads);
const char* InstallParticles(unsigned char* client, const G64Core* core);
const char* InstallQueries(unsigned char* server, const G64Core* core);

// Game thread, between frames.
void Remove(PassKind kind);

Stats ReadStats(PassKind kind);
}
