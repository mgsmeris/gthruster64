// The copy of all entity baselines (engine.dll 76860), made by workers while the game thread reads the packet.
//
// The client keeps two sets of baselines. When the server moves to the other one, the client copies the set in use over it,
// 8,192 entities in one go, and then reads the packet. Nothing in that packet reads the set being written: the baselines come
// from the set in use, and each entity that enters the view writes its new baseline to the other one (797A0). So the copy only
// has to be finished when the packet is, and an entity's own new baseline has to come after the copy of its old one.
//
// Each entity is claimed once. Who claims it writes it: a worker copies; the game thread, which is about to write a new baseline
// over all fields the copy would set, leaves the copy out. If a worker has the entity, the game thread waits for that one copy.
// At the end of the packet (packetwindow.h) the game thread helps with what is left, so it never waits for a worker to start.
//
// The two sets end with the same classes, positions, sizes and bytes as before; only the addresses of the blocks may differ.
#pragma once
#pragma warning(disable : 4324)   // padded by alignas: wanted, the threads do not share cache lines
#include <atomic>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>

#include "../core/g64core.h"
#include "packetwindow.h"

namespace baselinecopy
{
using enginepatch::At;
using enginepatch::FunctionSite;

constexpr FunctionSite CopySet = { 0x76860, 0xEC, 0x8ea95b74169040ccull };
constexpr FunctionSite SetBaseline = { 0x797A0, 0x7A, 0x51d7358be6874730ull };
constexpr FunctionSite New = { 0x1EA1F0, 0x14, 0xd917a00f29c3d4cdull }, Delete = { 0x855D0, 0x5, 0xcd2a8c6833e4ef8dull };
constexpr FunctionSite Construct = { 0x20A950, 0x28, 0xee34b2935c66c395ull }, Destroy = { 0x20A980, 0x43, 0x9688a04b3ad9faffull };
constexpr FunctionSite Free = { 0x1EA210, 0x14, 0x0e8d4a684338dd8dull }, FreeList = { 0x56910, 0x66, 0x63c7440f7a3fa5a3ull };   // called by these
constexpr size_t RvaCopyPadded = 0x20A9D0;                            // may be rewritten by packets.h
constexpr size_t CopySetCall = 0x9849B, SetBaselineCall = 0x97F10;

struct PackedEntity
{
    const void* serverClass;
    const void* clientClass;
    int32_t entity;
    int32_t references;
    char middle[0x28];
    void* data;
    int32_t bits;
    char tail[0x14];
};
static_assert(offsetof(PackedEntity, data) == 0x40 && offsetof(PackedEntity, bits) == 0x48 && sizeof(PackedEntity) == 0x60);

using CopySetFn = void(char* client, int from, int to);
using SetBaselineFn = void(char* client, int set, const void* clientClass, int entity, const void* data, int bytes);

enum Claim : uint8_t { Unclaimed, Claimed, Copied };

constexpr int Workers = 2;
constexpr int Piece = 256;   // entities a thread takes at once

struct Copy
{
    PackedEntity* const* from;
    PackedEntity** to;
    int toSet;
    bool running;
    G64Counter workers;
    alignas(64) std::atomic<int> next;
    alignas(64) std::atomic<uint8_t> claims[packetwindow::MaxEntities];
};
inline Copy g_copy;
inline const G64Core* g_core;
inline unsigned char* g_engine;

template <class Function>
Function* Shipped(size_t rva) { return reinterpret_cast<Function*>(g_engine + rva); }

inline void CopyEntity(const PackedEntity* from, PackedEntity*& to)
{
    if (!from)
    {
        if (!to) return;
        Shipped<void(PackedEntity*)>(Destroy.rva)(to);
        Shipped<void(void*, size_t)>(Delete.rva)(to, sizeof(PackedEntity));
        to = nullptr;
        return;
    }
    if (!to)
    {
        to = Shipped<PackedEntity*(PackedEntity*)>(Construct.rva)(Shipped<PackedEntity*(size_t)>(New.rva)(sizeof(PackedEntity)));
        to->references = 0;
    }
    to->entity = from->entity;
    to->clientClass = from->clientClass;
    to->serverClass = from->serverClass;
    Shipped<bool(PackedEntity*, const void*, int)>(RvaCopyPadded)(to, from->data, (from->bits + 7) >> 3);
}

inline bool TakeClaim(int entity)
{
    uint8_t expected = Unclaimed;
    return g_copy.claims[entity].compare_exchange_strong(expected, Claimed, std::memory_order_acquire);
}

inline void CopyPieces(void*)
{
    for (int first; (first = g_copy.next.fetch_add(Piece, std::memory_order_relaxed)) < packetwindow::MaxEntities;)
        for (int entity = first; entity < first + Piece; entity++)
        {
            if (!TakeClaim(entity)) continue;
            CopyEntity(g_copy.from[entity], g_copy.to[entity]);
            g_copy.claims[entity].store(Copied, std::memory_order_release);
        }
}

inline void Finish()
{
    if (!g_copy.running) return;
    CopyPieces(nullptr);
    g_core->Wait(&g_copy.workers, G64_FRAME);
    g_copy.running = false;
}

inline void Start(char* client, int from, int to)
{
    Finish();
    if (from == to) return Shipped<CopySetFn>(CopySet.rva)(client, from, to);
    const auto sets = reinterpret_cast<PackedEntity**>(client + packetwindow::BaselineSets);
    g_copy.from = sets + ptrdiff_t(from) * packetwindow::MaxEntities;
    g_copy.to = sets + ptrdiff_t(to) * packetwindow::MaxEntities;
    g_copy.toSet = to;
    memset(static_cast<void*>(g_copy.claims), Unclaimed, sizeof g_copy.claims);
    g_copy.next.store(0, std::memory_order_relaxed);
    g_copy.running = true;
    for (int worker = 0; worker < Workers; worker++) g_core->Submit(&CopyPieces, nullptr, G64_FRAME, &g_copy.workers);
}

// Until the worker that has the entity is done with it: one allocation and copy, unless the worker lost its processor.
inline void AwaitCopy(int entity)
{
    constexpr int SpinsBeforeYield = 4000;
    for (int spin = 0; g_copy.claims[entity].load(std::memory_order_acquire) != Copied; spin++)
        if (spin < SpinsBeforeYield) _mm_pause();
        else SwitchToThread();
}

// The new baseline of an entity that has entered the view.
inline void Set(char* client, int set, const void* clientClass, int entity, const void* data, int bytes)
{
    if (g_copy.running)
    {
        if (set != g_copy.toSet) Finish();
        else if (!TakeClaim(entity)) AwaitCopy(entity);
        else if (!g_copy.from[entity] || !g_copy.to[entity]) CopyEntity(g_copy.from[entity], g_copy.to[entity]);   // the copy makes or drops the object
    }
    Shipped<SetBaselineFn>(SetBaseline.rva)(client, set, clientClass, entity, data, bytes);
}

inline enginepatch::CallPatch g_copyPatch, g_setPatch;
inline unsigned char* g_stubs;   // kept for the life of the process
inline constexpr packetwindow::Part g_part = { [](char*, char*) {}, &Finish };

// Between packets, as Install.
inline const char* Remove()
{
    const char* const copy = g_copyPatch.Remove();
    const char* const set = g_setPatch.Remove();
    const char* const window = packetwindow::Drop(g_part);
    return copy ? copy : set ? set : window;
}

// Game thread, between packets. nullptr when installed, else why not.
inline const char* Install(unsigned char* engine, const G64Core* core)
{
    if (!core) return "the core is not loaded";
    if (g_copyPatch.Installed()) return "already installed";
    for (const FunctionSite& site : { CopySet, SetBaseline, New, Delete, Construct, Destroy, Free, FreeList })
        if (!enginepatch::MatchesBuild(engine, site)) return "a function it relies on differs from the known build";
    if (!g_stubs) g_stubs = enginepatch::AllocateNear(engine, 2 * enginepatch::AbsoluteJumpSize);
    if (!g_stubs) return "no memory near the module";
    g_engine = engine;
    g_core = core;
    if (const char* why = packetwindow::Add(engine, g_part)) return why;
    const bool written = g_copyPatch.Write(engine + CopySetCall, g_stubs, reinterpret_cast<const void*>(&Start)) &&
                         g_setPatch.Write(engine + SetBaselineCall, g_stubs + enginepatch::AbsoluteJumpSize, reinterpret_cast<const void*>(&Set));
    if (written) return nullptr;
    Remove();
    return "a code page could not be unprotected";
}
}
