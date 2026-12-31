// Model refresh after an addon mount, for engine.dll's CModelLoader (vtable 3CE1D8, slot 0x118, rva 117590).
//
// game.MountGMA (client.dll D8610) calls this engine function once for every .mdl in the mounted file. The
// shipped function first has the client (CHLClient slot 65, client 2084E0) and the server (CServerGameDLL
// slot 35, server 372E30) drop the cached model data of every animating entity: each walks its whole entity
// list, casts every entity to its animating class (__RTDynamicCast) and calls InvalidateMdlCache (client
// 1A1CE0, server 2BC570), which unlocks the entity's model in the model cache and deletes its CStudioHdr.
// Only then does it ask the model cache for the model and, when the cache holds it as an error model (its
// file was missing before the mount), flush it (IMDLCache slot 22, every type but the collision data),
// reset its error state and load its header and collision data again. A model that is not an error model
// is left as it is.
//
// So a mount of an addon with N models walked all entities 2N times and threw away the model data of every
// animating entity in the game, for models nothing was using; every entity then built its CStudioHdr again
// (with its virtual model when the model cache had let the unlocked header go), in game.MountGMA's own
// Steam callback for the entities the mount refreshes and in the next frames for all others.
//
// Only data the cache flushes can be left behind by an entity, and the cache flushes only an error model.
// Refresh() therefore asks first. For a model that is not an error model it makes the same cache calls as
// stock and drops nothing. For an error model it drops the model data of exactly the entities whose
// CStudioHdr came from it: the model is the entity's own, its virtual model includes it, or its header is
// the CStudioHdr's root or one of the included models' headers the CStudioHdr has cached (the only places a
// CStudioHdr keeps another model's header; the virtual model is the model cache's own and names the included
// models by handle). The walk is the DLL's own (same list, same cast, same InvalidateMdlCache), only with
// that test before the call. A DLL whose walk is not the known build gets its own walk called, as stock.
//
// One mount asks once per error model, a few hundred times in a busy join, and each walk met every entity's memory cold. The holders
// are not kept from one model of the mount to the next: between two of them game.MountGMA calls Lua, whose collector may run a
// script's finalizer, and that may give an entity a model. Instead a walk over the client's entities follows the entity list itself,
// in the same order, and has the memory of the next ones fetched ahead; a virtual model many entities share is searched once per walk.
// FindMDL and IsErrorModel move before the model cache lock; neither changes anything.
//
// The other callers of the two entity walks (a full model reload, engine 1176EA, 11656A, 1D0233) are not
// touched.
#pragma once
#include <windows.h>
#include <xmmintrin.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "engine/patch.h"

namespace modelrefresh
{
// engine.dll
constexpr size_t RvaRefresh = 0x117590;
constexpr size_t RvaClientDll = 0x611D00, RvaServerDll = 0xD9CBA0, RvaModelCache = 0xDBD258;
// The whole shipped function: its interface globals, the slots it calls and the flush flags are in these bytes.
inline const unsigned char RefreshCode[] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x0D, 0x5F, 0xA7, 0x4F, 0x00, 0x48, 0x8B, 0xFA,
    0x48, 0x85, 0xC9, 0x74, 0x09, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0x08, 0x02, 0x00, 0x00, 0x48, 0x8B, 0x0D, 0xE7, 0x55, 0xC8,
    0x00, 0x48, 0x85, 0xC9, 0x74, 0x09, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0x18, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x1D, 0x8A, 0x5C,
    0xCA, 0x00, 0x48, 0x8B, 0xCB, 0x48, 0x8B, 0x03, 0xFF, 0x90, 0xD0, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x0D, 0x77, 0x5C, 0xCA,
    0x00, 0x48, 0x8B, 0xD7, 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x30, 0x0F, 0xB7, 0xF8, 0x66, 0x85, 0xC0, 0x74, 0x75, 0x48, 0x8B,
    0x0D, 0x5F, 0x5C, 0xCA, 0x00, 0x0F, 0xB7, 0xD0, 0x4C, 0x8B, 0x01, 0x41, 0xFF, 0x90, 0xA8, 0x00, 0x00, 0x00, 0x84, 0xC0,
    0x74, 0x4D, 0x48, 0x8B, 0x0D, 0x47, 0x5C, 0xCA, 0x00, 0x41, 0xB8, 0xFB, 0xFF, 0xFF, 0xFF, 0x0F, 0xB7, 0xD7, 0x4C, 0x8B,
    0x09, 0x41, 0xFF, 0x91, 0xB0, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x0D, 0x2D, 0x5C, 0xCA, 0x00, 0x0F, 0xB7, 0xD7, 0x48, 0x8B,
    0x01, 0xFF, 0x90, 0x60, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x0D, 0x1A, 0x5C, 0xCA, 0x00, 0x0F, 0xB7, 0xD7, 0x48, 0x8B, 0x01,
    0xFF, 0x50, 0x50, 0x48, 0x8B, 0x0D, 0x0A, 0x5C, 0xCA, 0x00, 0x0F, 0xB7, 0xD7, 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x68, 0x48,
    0x8B, 0x0D, 0xFA, 0x5B, 0xCA, 0x00, 0x0F, 0xB7, 0xD7, 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x40, 0x48, 0x8B, 0x03, 0x48, 0x8B,
    0xCB, 0x48, 0x8B, 0x5C, 0x24, 0x30, 0x48, 0x83, 0xC4, 0x20, 0x5F, 0x48, 0xFF, 0xA0, 0xD8, 0x00, 0x00, 0x00,
};
constexpr size_t ClientDropSlot = 0x208, ServerDropSlot = 0x118;   // the entity walks, as the shipped function calls them

// IMDLCache (MDLCache004, GMod's layout: docs/gmod-datacache.md 2.2)
constexpr size_t SlotFindMdl = 0x30, SlotRelease = 0x40, SlotGetStudioHdr = 0x50, SlotGetVCollide = 0x68, SlotIsErrorModel = 0xA8,
                 SlotFlushHandle = 0xB0, SlotBeginLock = 0xD0, SlotEndLock = 0xD8, SlotIsDataLoaded = 0x138, SlotResetErrorModel = 0x160;
constexpr int FlushAllButCollision = ~4;   // the shipped function's flags (MDLCACHE_FLUSH_VCOLLIDE left out, IGNORELOCK set)
constexpr int DataStudioHdr = 0;           // MDLCACHE_STUDIOHDR

// CStudioHdr: the root header, the virtual model, then the included models' headers as they were looked up
// (CUtlVector: memory, size).
constexpr size_t StudioRoot = 0x00, StudioVirtualModel = 0x08, StudioGroupHeaders = 0x10, StudioGroupCount = 0x20;
// virtualmodel_t's groups (CUtlVector of virtualgroup_t, whose first field is the model's cache handle).
constexpr size_t VirtualGroups = 0x90, VirtualGroupCount = 0xA0, VirtualGroupStride = 0xE8;

// One DLL's walk over its animating entities, as its own drop function does it.
struct EntityWalk
{
    size_t rvaDrop;                       // the drop function the engine calls (client 2084E0, server 372E30)
    const unsigned char* dropCode; size_t dropSize;
    size_t rvaInvalidate;                 // InvalidateMdlCache
    const unsigned char* invalidateCode; size_t invalidateSize;
    size_t rvaList; bool listIsPointer;   // the entity list: a pointer to it (client) or the object (server)
    size_t rvaFirst;                      // FirstBaseEntity(list); 0: NextEnt(list, nullptr) gives the first
    size_t rvaNext, rvaCast, rvaSourceType, rvaAnimatingType;
    size_t handleOffset, studioOffset;    // the animating entity's model cache handle and its CStudioHdr*
    size_t nodesOffset;                   // in the list: its first node, read as FirstBaseEntity and NextBaseEntity do; 0: they are called
    enginepatch::FunctionSite first, next;   // of those two, where the nodes are read
};

inline const unsigned char ClientDropCode[] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x0D, 0x83, 0x9A, 0x67, 0x00, 0xE8, 0x5E, 0x55, 0x00, 0x00, 0x48, 0x8B,
    0xD8, 0x48, 0x85, 0xC0, 0x74, 0x4C, 0x48, 0x89, 0x7C, 0x24, 0x40, 0x33, 0xFF, 0x4C, 0x8D, 0x0D, 0x40, 0xBB, 0x6C, 0x00,
    0x89, 0x7C, 0x24, 0x20, 0x4C, 0x8D, 0x05, 0x5D, 0xBB, 0x6C, 0x00, 0x33, 0xD2, 0x48, 0x8B, 0xCB, 0xE8, 0x2B, 0x63, 0x3D,
    0x00, 0x48, 0x85, 0xC0, 0x74, 0x08, 0x48, 0x8B, 0xC8, 0xE8, 0xB6, 0x97, 0xF9, 0xFF, 0x48, 0x8B, 0x0D, 0x3F, 0x9A, 0x67,
    0x00, 0x48, 0x8B, 0xD3, 0xE8, 0xF7, 0x5B, 0x00, 0x00, 0x48, 0x8B, 0xD8, 0x48, 0x85, 0xC0, 0x75, 0xC0, 0x48, 0x8B, 0x7C,
    0x24, 0x40, 0x48, 0x83, 0xC4, 0x30, 0x5B, 0xC3,
};
// Up to the delete of the CStudioHdr: the handle at +1AECh, the CStudioHdr at +1AF0h.
inline const unsigned char ClientInvalidateCode[] = {
    0x48, 0x89, 0x6C, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x0F, 0xB7, 0x91, 0xEC, 0x1A, 0x00, 0x00, 0xBD, 0xFF, 0xFF,
    0x00, 0x00, 0x48, 0x8B, 0xF9, 0x66, 0x3B, 0xD5, 0x0F, 0x84, 0x19, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x0D, 0xAF, 0xC1, 0x8E,
    0x00, 0x48, 0x89, 0x5C, 0x24, 0x30, 0x48, 0x89, 0x74, 0x24, 0x38, 0x48, 0x8B, 0x01, 0xFF, 0x50, 0x50, 0x48, 0x8B, 0xC8,
    0x48, 0x8B, 0xD8, 0xE8, 0x0C, 0x06, 0x14, 0x00, 0x33, 0xF6, 0x48, 0x85, 0xC0, 0x74, 0x25, 0x48, 0x63, 0x8B, 0x90, 0x01,
    0x00, 0x00, 0x85, 0xC9, 0x74, 0x07, 0x48, 0x8B, 0x54, 0x19, 0x20, 0xEB, 0x03, 0x48, 0x8B, 0xD6, 0x48, 0x8B, 0x0D, 0x71,
    0xC1, 0x8E, 0x00, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0x50, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x0D, 0x61, 0xC1, 0x8E, 0x00, 0x0F,
    0xB7, 0x97, 0xEC, 0x1A, 0x00, 0x00, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0x50, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x9F, 0xF0, 0x1A,
    0x00, 0x00, 0x66, 0x89, 0xAF, 0xEC, 0x1A, 0x00, 0x00, 0x48, 0x85, 0xDB,
};
inline const unsigned char ServerDropCode[] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x33, 0xD2, 0x48, 0x8D, 0x0D, 0xB1, 0x15, 0xA7, 0x00, 0xE8, 0xAC, 0x03, 0xFD, 0xFF,
    0x48, 0x8B, 0xD8, 0x48, 0x85, 0xC0, 0x74, 0x4C, 0x48, 0x89, 0x7C, 0x24, 0x40, 0x33, 0xFF, 0x4C, 0x8D, 0x0D, 0x56, 0xEE,
    0xA0, 0x00, 0x89, 0x7C, 0x24, 0x20, 0x4C, 0x8D, 0x05, 0x0B, 0xBE, 0xA0, 0x00, 0x33, 0xD2, 0x48, 0x8B, 0xCB, 0xE8, 0x35,
    0xD4, 0x4B, 0x00, 0x48, 0x85, 0xC0, 0x74, 0x08, 0x48, 0x8B, 0xC8, 0xE8, 0xF4, 0x96, 0xF4, 0xFF, 0x48, 0x8B, 0xD3, 0x48,
    0x8D, 0x0D, 0x6A, 0x15, 0xA7, 0x00, 0xE8, 0x65, 0x03, 0xFD, 0xFF, 0x48, 0x8B, 0xD8, 0x48, 0x85, 0xC0, 0x75, 0xC0, 0x48,
    0x8B, 0x7C, 0x24, 0x40, 0x48, 0x83, 0xC4, 0x30, 0x5B, 0xC3,
};
// Up to the delete of the CStudioHdr: the handle at +1700h, the CStudioHdr at +16F8h.
inline const unsigned char ServerInvalidateCode[] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x20,
    0x0F, 0xB7, 0x91, 0x00, 0x17, 0x00, 0x00, 0xBD, 0xFF, 0xFF, 0x00, 0x00, 0x33, 0xF6, 0x48, 0x8B, 0xF9, 0x66, 0x3B, 0xD5,
    0x74, 0x45, 0x48, 0x8B, 0x0D, 0x1F, 0x9A, 0xC4, 0x00, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0x50, 0x01, 0x00, 0x00, 0x48, 0x8B,
    0x8F, 0xF8, 0x16, 0x00, 0x00, 0x48, 0x39, 0x71, 0x08, 0x74, 0x28, 0x48, 0x8B, 0x09, 0x48, 0x63, 0x81, 0x90, 0x01, 0x00,
    0x00, 0x85, 0xC0, 0x74, 0x07, 0x48, 0x8B, 0x54, 0x08, 0x20, 0xEB, 0x03, 0x48, 0x8B, 0xD6, 0x48, 0x8B, 0x0D, 0xEA, 0x99,
    0xC4, 0x00, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0x50, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x9F, 0xF8, 0x16, 0x00, 0x00, 0x48, 0x85,
    0xDB,
};

inline const EntityWalk ClientWalk = { 0x2084E0, ClientDropCode, sizeof ClientDropCode, 0x1A1CE0, ClientInvalidateCode, sizeof ClientInvalidateCode,
                                       0x881F70, true, 0x20DA50, 0x20E130, 0x5DE848, 0x8D4070, 0x8D4048, 0x1AEC, 0x1AF0, 0x80008,
                                       { 0x20DA50, 0x36, 0xd723aac9b2986b19ull }, { 0x20E130, 0x94, 0x55f34e856e4bbfc9ull } };
inline const EntityWalk ServerWalk = { 0x372E30, ServerDropCode, sizeof ServerDropCode, 0x2BC570, ServerInvalidateCode, sizeof ServerInvalidateCode,
                                       0xDE43F0, false, 0, 0x3431F0, 0x8302A4, 0xD7EC70, 0xD81CB0, 0x1700, 0x16F8, 0, {}, {} };

inline unsigned char* g_engine;

// Since the game started: models refreshed, of those error models (flushed and loaded again), entities the
// narrowed walks visited and of those dropped. Written on the game thread only; the report reads differences.
inline std::atomic<uint64_t> g_refreshed{0}, g_errorModels{0}, g_visited{0}, g_dropped{0}, g_ownWalks{0};

inline void Count(std::atomic<uint64_t>& total, uint64_t more) { total.store(total.load(std::memory_order_relaxed) + more, std::memory_order_relaxed); }

template <class R, class... A> R VCall(void* object, size_t offset, A... args)
{
    return reinterpret_cast<R (*)(void*, A...)>((*static_cast<void***>(object))[offset / 8])(object, args...);
}

template <class T> T Read(const void* at, size_t offset) { T value; memcpy(&value, static_cast<const char*>(at) + offset, sizeof value); return value; }

// Whether a virtual model includes the given model, asked once per walk for the virtual models that many entities share.
class IncludeSearch
{
public:
    explicit IncludeSearch(uint16_t handle) : handle_(handle) {}

    bool Includes(const char* virtualModel)
    {
        Answer& answer = answers_[(reinterpret_cast<uintptr_t>(virtualModel) >> 4) % Answers];
        if (answer.virtualModel != virtualModel) answer = { virtualModel, Search(virtualModel) };
        return answer.includes;
    }

private:
    bool Search(const char* virtualModel) const
    {
        const char* groups = Read<const char*>(virtualModel, VirtualGroups);
        const int count = Read<int>(virtualModel, VirtualGroupCount);
        for (int i = 0; groups && i < count; i++)
            if (static_cast<uint16_t>(Read<uintptr_t>(groups, size_t(i) * VirtualGroupStride)) == handle_) return true;
        return false;
    }

    static constexpr size_t Answers = 128;   // a virtual model that meets another in its place is searched again
    struct Answer { const char* virtualModel; bool includes; };
    const uint16_t handle_;
    Answer answers_[Answers] = {};
};

// True when the entity's cached model data comes from the given model: it is the entity's model, one of the
// models its virtual model includes, or its header is the CStudioHdr's root or one of the include headers it
// has looked up. The virtual model is alive while the CStudioHdr is: the entity holds its model locked.
inline bool HoldsModel(const void* animating, size_t handleOffset, size_t studioOffset, uint16_t handle, const void* header, IncludeSearch& includes)
{
    if (Read<uint16_t>(animating, handleOffset) == handle) return true;
    const void* studio = Read<const void*>(animating, studioOffset);
    if (!studio) return false;
    if (header)
    {
        if (Read<const void*>(studio, StudioRoot) == header) return true;
        const void* const* headers = Read<const void* const*>(studio, StudioGroupHeaders);
        const int count = Read<int>(studio, StudioGroupCount);
        for (int i = 0; headers && i < count; i++)
            if (headers[i] == header) return true;
    }
    const char* virtualModel = Read<const char*>(studio, StudioVirtualModel);
    return virtualModel && includes.Includes(virtualModel);
}

// A walk resolved in a loaded DLL.
struct Walker
{
    using FirstFn = void* (*)(void* list);
    using NextFn = void* (*)(void* list, void* previous);
    using CastFn = void* (*)(void* object, long vfDelta, void* sourceType, void* targetType, int isReference);
    using InvalidateFn = void (*)(void* animating);
    void* list;
    FirstFn first;   // null: next(list, nullptr) gives the first entity
    NextFn next;
    CastFn cast;     // __RTDynamicCast
    void* sourceType; void* animatingType;
    InvalidateFn invalidate;
    size_t handleOffset, studioOffset;
    size_t nodesOffset = 0;   // 0: the entities come from first and next
};

inline Walker Resolve(unsigned char* base, const EntityWalk& walk)
{
    return { walk.listIsPointer ? *reinterpret_cast<void**>(base + walk.rvaList) : base + walk.rvaList,
             walk.rvaFirst ? reinterpret_cast<Walker::FirstFn>(base + walk.rvaFirst) : nullptr,
             reinterpret_cast<Walker::NextFn>(base + walk.rvaNext), reinterpret_cast<Walker::CastFn>(base + walk.rvaCast),
             base + walk.rvaSourceType, base + walk.rvaAnimatingType, reinterpret_cast<Walker::InvalidateFn>(base + walk.rvaInvalidate),
             walk.handleOffset, walk.studioOffset, walk.nodesOffset };
}

// Walker::cast for one walk over the entities, asked once per class. What __RTDynamicCast answers for an object depends only on the
// class its vftable belongs to: how far the animating part lies from the object's start, or that there is none. It lives for one walk,
// so a DLL loaded again cannot meet the answers of the one before.
class ClassCasts
{
public:
    explicit ClassCasts(const Walker& walker) : walker_(walker) {}

    void* Animating(void* entity)
    {
        const auto vftable = Read<uintptr_t>(entity, 0);
        Answer& answer = answers_[(vftable >> 4) % Answers];
        if (answer.vftable != vftable)
        {
            void* animating = walker_.cast(entity, 0, walker_.sourceType, walker_.animatingType, 0);
            answer = { vftable, animating != nullptr, animating ? static_cast<char*>(animating) - static_cast<char*>(entity) : 0 };
        }
        return answer.animates ? static_cast<char*>(entity) + answer.offset : nullptr;
    }

private:
    static constexpr size_t Answers = 256;   // a class that meets another in its place is cast again
    struct Answer { uintptr_t vftable; bool animates; ptrdiff_t offset; };
    const Walker& walker_;
    Answer answers_[Answers] = {};
};

// The client's entity list: a chain of nodes, the first at Walker::nodesOffset. A node without an object, or whose object is no
// entity, is passed over.
struct EntityNode
{
    void* object;   // IClientUnknown
    char serial[0x10];
    const EntityNode* next;
};
static_assert(offsetof(EntityNode, next) == 0x18);
constexpr size_t SlotBaseEntity = 0x38;

// Calls `visit` with every entity, in the order of the DLL's own walk.
template <class Visit>
void ForEachEntity(const Walker& walker, Visit&& visit)
{
    if (!walker.nodesOffset)
    {
        for (void* entity = walker.first ? walker.first(walker.list) : walker.next(walker.list, nullptr); entity; entity = walker.next(walker.list, entity))
            visit(entity);
        return;
    }
    constexpr int NodesAhead = 16;
    const auto* const start = Read<const EntityNode*>(walker.list, walker.nodesOffset);
    const EntityNode* ahead = start;
    const auto fetchNext = [&]
    {
        if (!ahead) return;
        // Where the fields of an animating entity are. A fetch beyond a smaller object does no harm.
        _mm_prefetch(static_cast<const char*>(ahead->object), _MM_HINT_T0);
        _mm_prefetch(static_cast<const char*>(ahead->object) + walker.handleOffset, _MM_HINT_T0);
        ahead = ahead->next;
    };
    for (int i = 0; i < NodesAhead; i++) fetchNext();
    for (const EntityNode* node = start; node; node = node->next)
    {
        fetchNext();
        if (!node->object) continue;
        if (void* entity = VCall<void*>(node->object, SlotBaseEntity)) visit(entity);
    }
}

// The DLL's own walk with the test before each InvalidateMdlCache.
inline void DropHolders(const Walker& walker, uint16_t handle, const void* header)
{
    uint64_t visited = 0, dropped = 0;
    ClassCasts casts(walker);
    IncludeSearch includes(handle);
    // The entities are tested a few at a time, their CStudioHdrs fetched together.
    constexpr size_t BatchSize = 16;
    void* batch[BatchSize];
    size_t waiting = 0;
    const auto testBatch = [&]
    {
        for (size_t i = 0; i < waiting; i++)
        {
            if (!HoldsModel(batch[i], walker.handleOffset, walker.studioOffset, handle, header, includes)) continue;
            walker.invalidate(batch[i]);
            dropped++;
        }
        waiting = 0;
    };
    ForEachEntity(walker, [&](void* entity)
    {
        void* animating = casts.Animating(entity);
        if (!animating) return;
        visited++;
        _mm_prefetch(Read<const char*>(animating, walker.studioOffset), _MM_HINT_T0);
        batch[waiting++] = animating;
        if (waiting == BatchSize) testBatch();
    });
    testBatch();
    Count(g_visited, visited);
    Count(g_dropped, dropped);
}

inline bool KnownWalk(const unsigned char* base, const EntityWalk& walk)
{
    return !memcmp(base + walk.rvaDrop, walk.dropCode, walk.dropSize) && !memcmp(base + walk.rvaInvalidate, walk.invalidateCode, walk.invalidateSize) &&
           (!walk.nodesOffset || (enginepatch::MatchesBuild(base, walk.first) && enginepatch::MatchesBuild(base, walk.next)));
}

// The drop the engine would make through `dll` (the client's or server's interface): the narrowed walk when the
// slot is the known function of the known build, else the DLL's own walk.
inline void DropFor(void* dll, size_t slot, const EntityWalk& walk, const char* name, uint16_t handle, const void* header)
{
    if (!dll) return;
    const void* function = (*static_cast<void***>(dll))[slot / 8];
    HMODULE owner = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(function), &owner))
    {
        auto* base = reinterpret_cast<unsigned char*>(owner);
        if (base + walk.rvaDrop == function && KnownWalk(base, walk)) { DropHolders(Resolve(base, walk), handle, header); return; }
    }
    Count(g_ownWalks, 1);
    VCall<void>(dll, slot, name);
}

inline void Refresh(void* /*loader*/, const char* name)
{
    unsigned char* en = g_engine;
    void* cache = *reinterpret_cast<void**>(en + RvaModelCache);
    Count(g_refreshed, 1);
    // FindMDL and IsErrorModel only look the name and its flag up. The header is asked for only when it is in
    // memory: an error model's header that the cache let go cannot be held by any entity.
    // Handles go out zero-extended, as the shipped function passes them.
    const uint16_t handle = VCall<uint16_t>(cache, SlotFindMdl, name);
    const unsigned arg = handle;
    const bool error = handle != 0 && VCall<bool>(cache, SlotIsErrorModel, arg);
    if (error)
    {
        Count(g_errorModels, 1);
        const void* header = VCall<bool>(cache, SlotIsDataLoaded, arg, DataStudioHdr) ? VCall<const void*>(cache, SlotGetStudioHdr, arg) : nullptr;
        DropFor(*reinterpret_cast<void**>(en + RvaClientDll), ClientDropSlot, ClientWalk, name, handle, header);
        DropFor(*reinterpret_cast<void**>(en + RvaServerDll), ServerDropSlot, ServerWalk, name, handle, header);
    }
    VCall<void>(cache, SlotBeginLock);
    if (handle != 0)
    {
        if (error)
        {
            VCall<void>(cache, SlotFlushHandle, arg, FlushAllButCollision);
            VCall<void>(cache, SlotResetErrorModel, arg);
            VCall<void*>(cache, SlotGetStudioHdr, arg);
            VCall<void*>(cache, SlotGetVCollide, arg);
        }
        VCall<int>(cache, SlotRelease, arg);
    }
    VCall<void>(cache, SlotEndLock);
}

// nullptr when the site is the known build, else why not.
inline const char* CheckSite(const unsigned char* engine)
{
    if (memcmp(engine + RvaRefresh, RefreshCode, sizeof RefreshCode)) return "the model refresh differs from the known build (or is already rewritten)";
    return nullptr;
}

inline bool Write(unsigned char* at, const void* bytes, size_t n)
{
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

inline unsigned char* g_stub;   // where the entry jump leads while installed

// Jump stub in mem (16 bytes, within 2 GB of engine), then the entry jump.
inline bool HookSite(unsigned char* engine, unsigned char* mem)
{
    g_engine = engine;
    enginepatch::WriteAbsoluteJump(mem, reinterpret_cast<const void*>(&Refresh));
    FlushInstructionCache(GetCurrentProcess(), mem, enginepatch::AbsoluteJumpSize);
    g_stub = mem;
    const enginepatch::Rel32Instruction jmp = enginepatch::Rel32(0xE9, engine + RvaRefresh, mem);
    return Write(engine + RvaRefresh, jmp.bytes, sizeof jmp.bytes);
}

// nullptr when the entry is the engine's again, else why not (a jump that is no longer ours is left).
inline const char* Unhook(unsigned char* engine)
{
    const enginepatch::Rel32Instruction jmp = enginepatch::Rel32(0xE9, engine + RvaRefresh, g_stub);
    return enginepatch::RestoreWhy(enginepatch::RestoreCode(engine + RvaRefresh, jmp.bytes, RefreshCode, sizeof jmp.bytes),
                                   "the model refresh's entry was rewritten by another module since");
}
}
