// The search for the client's entities whose time to think has come (client.dll 20C820, every frame). It goes along the list of
// all that think and calls 20C2A0 for each. The first thing that reads of an entity that is due is the entity itself, somewhere in
// memory, so most of the search is waiting.
//
// The call goes to a function here that calls the shipped one and brings one more entity, a few places ahead in the list, into the
// cache. No script runs during the search, so the list stays as it is. Looking ahead only reads the lists; of an entity it asks the
// cache for two addresses, which has no effect should one no longer be valid.
//
// The walk that simulates all entities (208A10) was tried in the same way and gained nothing: there the processor already works on
// the next entities while it waits.
#pragma once
#include <xmmintrin.h>
#include "detour.h"

namespace thinkwalk
{
using enginepatch::At;
using enginepatch::FunctionSite;

constexpr FunctionSite Walk = { 0x20C820, 0x5A8, 0xd83fb6fce6b40115ull };
constexpr FunctionSite AddThinker = { 0x20C2A0, 0x11D, 0xb755998c2e6effe7ull };
constexpr size_t AddThinkerCall = 0x20C8CA;

constexpr size_t RvaGlobalVars = 0x8818F8, GlobalVarsTime = 0x10;
constexpr size_t RvaEntitySlots = 0x881F78, SlotSize = 0x20, SlotEntity = 0x08;
constexpr size_t RvaThinkAlways = 0x64C0B8;   // the time of an entity that thinks every frame
constexpr size_t EntityMoveParent = 0x20C;    // the second thing read of an entity
constexpr uint32_t HandleSlotMask = 0x3FFF;
constexpr uint16_t EndOfList = 0xFFFF;

struct Thinker
{
    uint32_t entity;   // a handle
    double time;
    double lastTime;
    int lastWalk;
    uint16_t unknown[2];
    uint16_t previous, next;   // places in ThinkList::thinkers
};
static_assert(sizeof(Thinker) == 0x28 && offsetof(Thinker, lastWalk) == 0x18 && offsetof(Thinker, next) == 0x22);

struct ThinkList
{
    void* functions;
    Thinker* thinkers;
    char unknown[8];
    uint16_t first;
};
static_assert(offsetof(ThinkList, first) == 0x18);

using AddThinkerFn = void(ThinkList*, Thinker*, bool force, int* count, Thinker** due);

constexpr int Ahead = 12;   // how many places before its turn an entity is fetched

inline unsigned char* g_client;
inline uint16_t g_nextToFetch = EndOfList;   // game thread only

inline bool IsDue(const Thinker& thinker)
{
    return thinker.time == At<double>(g_client, RvaThinkAlways) || thinker.time <= At<double>(At<const char*>(g_client, RvaGlobalVars), GlobalVarsTime);
}

inline void FetchOneMore(const Thinker* thinkers)
{
    if (g_nextToFetch == EndOfList) return;
    const Thinker& thinker = thinkers[g_nextToFetch];
    g_nextToFetch = thinker.next;
    if (!IsDue(thinker)) return;   // passed over without a look at the entity
    const char* const self = At<const char*>(At<const char*>(g_client, RvaEntitySlots), (thinker.entity & HandleSlotMask) * SlotSize + SlotEntity);
    _mm_prefetch(self, _MM_HINT_T0);
    _mm_prefetch(self + EntityMoveParent, _MM_HINT_T0);
}

inline void AddThinkerAhead(ThinkList* list, Thinker* thinker, bool force, int* count, Thinker** due)
{
    if (thinker == &list->thinkers[list->first])
    {
        g_nextToFetch = list->first;
        for (int i = 0; i < Ahead; i++) FetchOneMore(list->thinkers);
    }
    FetchOneMore(list->thinkers);
    reinterpret_cast<AddThinkerFn*>(g_client + AddThinker.rva)(list, thinker, force, count, due);
}

// ---------------------------------------------------------------- installing

inline enginepatch::CallPatch g_patch;
inline unsigned char* g_stub;   // kept for the life of the process

// Game thread, between frames. nullptr when installed, else why not.
inline const char* Install(unsigned char* client)
{
    if (g_patch.Installed()) return "already installed";
    if (!enginepatch::MatchesBuild(client, Walk) || !enginepatch::MatchesBuild(client, AddThinker)) return "a function of the walk differs from the known build";
    if (!enginepatch::CallsFunction(client, AddThinkerCall, AddThinker.rva)) return "the call differs from the known build";
    if (!g_stub) g_stub = enginepatch::AllocateNear(client, enginepatch::AbsoluteJumpSize);
    if (!g_stub) return "no memory near the module";
    g_client = client;
    return g_patch.Write(client + AddThinkerCall, g_stub, reinterpret_cast<const void*>(&AddThinkerAhead)) ? nullptr : "a code page could not be unprotected";
}
}
