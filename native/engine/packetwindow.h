// The time in which the client reads the entity updates of one packet: the call of CClientState::ReadPacketEntities (78FB0) in
// CL_ProcessPacketEntities (981F0). packetreader.h and baselinecopy.h let workers do part of that work; both hang on this call,
// so that no worker still reads the packet, a baseline or an entity list once it has returned.
//
// Two functions free what the workers read while the packet may still be open, so the parts end before they run:
//   - FreeBaselines (76BB0), when a change comes for an entity the client does not have (97A00): it drops all baselines and asks
//     for a full update;
//   - CClientState::Disconnect (217780), which Host_Error calls before its longjmp: it frees the packet, classes and baselines.
// The longjmp itself unwinds through the __finally here.
//
// The hashes of the functions whose calls are redirected are checked here, before the first change to them.
//
// Game thread only.
#pragma once
#include "detour.h"

namespace packetwindow
{
using enginepatch::At;
using enginepatch::FunctionSite;

constexpr FunctionSite ProcessPacket = { 0x981F0, 0x568, 0x989a502e1341bfc8ull };    // CL_ProcessPacketEntities
constexpr FunctionSite CopyNewEntity = { 0x97BE0, 0x491, 0x6db6c0247bb16913ull };    // CL_CopyNewEntity
constexpr FunctionSite ReadUpdates = { 0x78FB0, 0x371, 0x517e700460710dc7ull };      // ReadPacketEntities
constexpr FunctionSite FreeBaselines = { 0x76BB0, 0x80, 0xad1a0964459f2f63ull };
constexpr FunctionSite Disconnect = { 0x217780, 0x187, 0x6076b25e9bdc3613ull };
constexpr size_t FreeBaselinesMoved = 5, DisconnectMoved = 5;   // mov [rsp+8], rbx
constexpr size_t ReadUpdatesCall = 0x9854F;
constexpr size_t RvaClientState = 0x656200;

constexpr int MaxEntities = 8192;

// CClientState
constexpr size_t BaselineSets = 0x2D0;                                    // two sets of MaxEntities PackedEntity*
constexpr size_t Classes = 0x202D0, ClassCount = 0x202D8, ClassBits = 0x202DC;
constexpr size_t StringTables = 0x20AE8;

// CEntityReadInfo
constexpr size_t HeaderBase = 0x2C, HeaderCount = 0x30, PacketBits = 0x38, BaselineSet = 0x48, UpdatesBaselines = 0x4C;

using ReadUpdatesFn = void(char* client, char* updates);
using FreeBaselinesFn = void(char* client);
using DisconnectFn = void(char* client, const char* reason, bool showMainMenu);

// What one rewrite does around the reading. `end` also runs after a packet the engine gave up.
struct Part
{
    void (*begin)(char* client, char* updates);
    void (*end)();
};

inline constexpr int MaxParts = 2;
inline Part g_parts[MaxParts];
inline int g_partCount;
inline enginepatch::CallPatch g_patch;
inline enginepatch::Detour g_freePatch, g_disconnectPatch;
inline FreeBaselinesFn* g_shippedFree;
inline DisconnectFn* g_shippedDisconnect;
inline unsigned char* g_engine;
inline unsigned char* g_stub;   // kept for the life of the process

inline void EndParts()
{
    for (int part = 0; part < g_partCount; part++) g_parts[part].end();
}

inline void EndAndFreeBaselines(char* client)
{
    EndParts();
    g_shippedFree(client);
}

inline void EndAndDisconnect(char* client, const char* reason, bool showMainMenu)
{
    EndParts();
    g_shippedDisconnect(client, reason, showMainMenu);
}

inline void Read(char* client, char* updates)
{
    __try
    {
        for (int part = 0; part < g_partCount; part++) g_parts[part].begin(client, updates);
        reinterpret_cast<ReadUpdatesFn*>(g_engine + ReadUpdates.rva)(client, updates);
    }
    __finally
    {
        EndParts();
    }
}

inline const char* RemovePatches()
{
    const char* const read = g_patch.Remove();
    const char* const freeing = g_freePatch.Remove();
    const char* const disconnect = g_disconnectPatch.Remove();
    return read ? read : freeing ? freeing : disconnect;
}

// Between packets. nullptr when the part is in place, else why not.
inline const char* Add(unsigned char* engine, const Part& part)
{
    if (g_partCount == MaxParts) return "no room for another part";
    if (!g_patch.Installed())
    {
        for (const FunctionSite& site : { ProcessPacket, CopyNewEntity, ReadUpdates })
            if (!enginepatch::MatchesBuild(engine, site)) return "the packet functions differ from the known build";
        if (!g_stub) g_stub = enginepatch::AllocateNear(engine, enginepatch::AbsoluteJumpSize);
        if (!g_stub) return "no memory near the module";
        g_engine = engine;
        const char* why = g_freePatch.Install(engine, FreeBaselines, FreeBaselinesMoved, &EndAndFreeBaselines, g_shippedFree);
        if (!why) why = g_disconnectPatch.Install(engine, Disconnect, DisconnectMoved, &EndAndDisconnect, g_shippedDisconnect);
        if (!why && !g_patch.Write(engine + ReadUpdatesCall, g_stub, reinterpret_cast<const void*>(&Read))) why = "a code page could not be unprotected";
        if (why)
        {
            RemovePatches();
            return why;
        }
    }
    g_parts[g_partCount++] = part;
    return nullptr;
}

// Between packets, after the part's own changes are taken back.
inline const char* Drop(const Part& part)
{
    for (int i = 0; i < g_partCount; i++)
        if (g_parts[i].begin == part.begin)
        {
            g_parts[i] = g_parts[--g_partCount];
            return g_partCount ? nullptr : RemovePatches();
        }
    return nullptr;
}
}
