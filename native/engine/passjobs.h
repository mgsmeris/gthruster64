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
#pragma once
#include <cstdint>
#include "../core/g64core.h"

namespace passjobs
{
// CParallelProcessor as the engine lays it out (offsets 0, 8, 10h). The items are 8-byte pointers.
struct Processor
{
    void (*work)(void** item);
    void (*begin)();            // may be null
    void (*end)();              // may be null
};

// The replacement's contract, for any thread count: runs every item once.
// workers: threads the scheduler has besides the caller.
void RunPass(const G64Core& core, int workers, const Processor& processor, void** items, uint32_t count, int maxThreads);

struct Stats
{
    uint64_t passes, items, jobs;
};

// nullptr when the function is the known build, else why not.
const char* CheckSites(const unsigned char* client);

// Game thread, between frames. core must outlive the hook.
const char* Install(unsigned char* client, const G64Core* core);

// Game thread, between frames.
void Remove();

Stats ReadStats();
}
