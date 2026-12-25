// Displacement shadow decals cut ahead of the frame that first shows them (option disp_shadows_ahead, docs/skybox-coverage.md, "First
// view of a place").
//
// A shadow on terrain is a decal per displacement. The engine makes the decal when the shadow is projected, but cuts the shadow
// against the displacement's triangles only when a view first draws it: CDispInfo's virtual D8890 (GetIndexAndVertexCount...,
// asked by CShadowMgr::RenderShadowList) walks the displacement's nodes (DAC80), clips each triangle to the shadow's four sides and
// allocates one fragment for each that is left (D8140). A place seen for the first time has all its decals cut in one frame.
//
// This remembers the decals as they are made (virtual D7180) and has the same engine function cut the ones that stayed unchanged for
// some frames, between frames and for a bounded time. The cut depends on the displacement, the shadow's projection and its extra clip
// planes. When a shadow is projected again its decals are removed (virtual DB890) and made anew, which empties what is remembered of
// them. The planes can go without that (the client drops them when a shadow far away becomes a simple one), so what the cut read of
// the shadow is compared at the first draw, and a decal cut from anything else is cut again there. So a view finds what it would have
// made itself. What is not ready in time is cut on demand, as ever.
//
// Three limits. Fragments are numbered with 16 bits for the whole map: none is cut ahead above MostFragmentsAhead of them, and when
// views need the room, what was cut ahead and never drawn is given back. The displacements' destructor (virtual D7020) empties
// everything: no displacement of an old map is touched. Everything is the game thread's.
//
// The four virtuals are replaced in CDispInfo's table (data, not code); removal puts the engine's functions back.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <deque>
#include <vector>

#include "dispshadow.h"

namespace dispshadow::ahead
{
constexpr size_t RvaVirtuals = 0x3CA768;                                                    // CDispInfo's, of its first base
constexpr size_t RvaDestroy = 0xD7020, RvaAdd = 0xD7180, RvaRemove = 0xDB890, RvaCounts = 0xD8890, RvaFreeFragments = 0xD8670;
constexpr size_t SlotDestroy = 0, SlotAdd = 10, SlotRemove = 11, SlotCounts = 12;
constexpr size_t RvaClip = 0x14DA90;                                                        // the manager's ProjectAndClipVertices: how it finds a shadow
constexpr size_t ManagerShadows = 0x10, ShadowSize = 0x160;                                 // the manager's array, by shadow number
constexpr size_t ProjectionSize = 0x4C;                                                     // of a shadow: matrix, falloff offset, distance, falloff
constexpr size_t ShadowPlanes = 0xF8, ShadowPlanesSize = 0x44;                              // of a shadow: count, four normals, four distances
constexpr size_t DecalFlags = 0xC, DecalCounts = 0xE;
constexpr uint8_t FlagCut = 8, FlagOutside = 4, FlagNodes = 1;                              // of DecalFlags: its fragments are made; it touches nothing; the nodes it touches are known

constexpr size_t Handles = 65536;                   // decals are numbered with 16 bits
constexpr uint32_t RestFrames = 3;                  // a decal that lived this long is not that of a shadow that moves every frame
constexpr double MsPerFrame = 0.25;
constexpr int MostFragmentsAhead = 40000;      // a view of the largest map measured needs 22,000
constexpr int GiveBackAbove = 56000;

using DestroyFn = void* (*)(void* disp, unsigned flags);
using AddFn = uint16_t (*)(void* disp, uint16_t shadow);
using RemoveFn = void (*)(void* disp, uint16_t decal);
using CountsFn = bool (*)(void* disp, uint16_t decal, int* vertices, int* indices);

// The engine's own functions, as the table had them.
struct Engine
{
    DestroyFn destroy = nullptr;
    AddFn add = nullptr;
    RemoveFn remove = nullptr;
    CountsFn counts = nullptr;
    RemoveFn freeFragments = nullptr;
};
struct Totals
{
    uint64_t ahead = 0, aheadDrawn = 0, onDemand = 0, onDemandRested = 0, givenBack = 0, cutAgain = 0;    // decals; rested: they could have been cut ahead
    int64_t aheadTicks = 0, onDemandTicks = 0;
};
struct Decal
{
    void* disp = nullptr;       // null: no decal of this number is known
    uint32_t life = 0;          // goes up when the number is used again
    uint32_t madeIn = 0;        // frame
    int fragments = 0;          // of its cut
    bool cutAhead = false;      // and not drawn yet
    uint64_t cutFrom = 0;       // then: CutInputs of its shadow
};
struct Waiting { uint32_t life; uint16_t decal; };

inline Engine g_real;
inline Totals g_totals;
inline std::vector<Decal> g_known;          // by decal number; empty while not installed
inline std::deque<Waiting> g_waiting;       // oldest first
inline uint32_t g_frame;
inline int g_inUse;                         // fragments of the decals known here; the engine's pool keeps no count of its own that holds
inline bool g_full;                         // fragments were given back on this map: no more ahead

inline char* DecalAt(uint16_t decal) { return At<char*>(g_engine, RvaDecals) + size_t(decal) * DecalSize; }
// The decal was cut. A fragment of n vertices makes n - 2 triangles, and the decal has the sums.
inline void CountFragments(uint16_t decal)
{
    Decal& d = g_known[decal];
    g_inUse -= d.fragments;
    d.fragments = (At<uint16_t>(DecalAt(decal), DecalCounts) - At<uint16_t>(DecalAt(decal), DecalCounts + 2)) / 2;
    g_inUse += d.fragments;
}
inline int64_t Now() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

// A hash of all the cut reads of the decal's shadow.
inline uint64_t CutInputs(uint16_t decal)
{
    const char* const shadow = At<char*>(At<char*>(g_engine, RvaShadowMgr), ManagerShadows) + size_t(At<uint16_t>(DecalAt(decal), DecalShadow)) * ShadowSize;
    unsigned char inputs[ProjectionSize + ShadowPlanesSize];
    memcpy(inputs, shadow, ProjectionSize);
    memcpy(inputs + ProjectionSize, shadow + ShadowPlanes, ShadowPlanesSize);
    return enginepatch::Fnv1a(inputs, sizeof inputs);
}
// The decal is as if it was never cut. The nodes it touches come from the shadow's projection, so they are looked for again too.
inline void Uncut(void* disp, uint16_t decal)
{
    g_real.freeFragments(disp, decal);
    At<uint8_t>(DecalAt(decal), DecalFlags) &= static_cast<uint8_t>(~(FlagCut | FlagNodes));
    At<uint32_t>(DecalAt(decal), DecalCounts) = 0;
    CountFragments(decal);
}

// No displacement of before is touched again. The destructor leaves the decals' fragments in the engine's pool: they stay counted until
// the decal itself is removed.
inline void Forget()
{
    for (Decal& d : g_known) d = { nullptr, d.life + 1, 0, d.fragments };
    g_waiting.clear();
    g_full = false;
}

inline void* Destroy(void* disp, unsigned flags)
{
    Forget();
    return g_real.destroy(disp, flags);
}

inline uint16_t Add(void* disp, uint16_t shadow)
{
    const uint16_t decal = g_real.add(disp, shadow);
    if (decal == NoHandle) return decal;
    Decal& d = g_known[decal];
    d = { disp, d.life + 1, g_frame };
    g_waiting.push_back({ d.life, decal });
    return decal;
}

inline void Remove(void* disp, uint16_t decal)
{
    if (decal != NoHandle)
    {
        g_inUse -= g_known[decal].fragments;
        g_known[decal] = { nullptr, g_known[decal].life + 1 };
    }
    g_real.remove(disp, decal);
}

// Views need the numbers: the decals cut ahead that none has drawn go back to uncut.
inline void GiveBack()
{
    for (size_t i = 0; i < g_known.size(); i++)
    {
        Decal& d = g_known[i];
        if (!d.cutAhead) continue;
        d.cutAhead = false;
        Uncut(d.disp, static_cast<uint16_t>(i));
        g_totals.givenBack++;
    }
    g_waiting.clear();
    g_full = true;
}

// A view asks for the decal's counts, which cuts it when it is not cut yet.
inline bool Counts(void* disp, uint16_t decal, int* vertices, int* indices)
{
    Decal& d = g_known[decal];
    if (d.cutAhead && CutInputs(decal) != d.cutFrom)
    {
        Uncut(disp, decal);
        d.cutAhead = false;
        g_totals.cutAgain++;
    }
    if (At<uint8_t>(DecalAt(decal), DecalFlags) & (FlagCut | FlagOutside))
    {
        g_totals.aheadDrawn += d.cutAhead;
        d.cutAhead = false;
        return g_real.counts(disp, decal, vertices, indices);
    }
    if (!g_full && g_inUse > GiveBackAbove) GiveBack();
    g_totals.onDemand++;
    g_totals.onDemandRested += d.disp && g_frame - d.madeIn >= RestFrames;
    const int64_t start = Now();
    const bool drawn = g_real.counts(disp, decal, vertices, indices);
    g_totals.onDemandTicks += Now() - start;
    CountFragments(decal);
    return drawn;
}

// Game thread, between frames, once for each: cuts the decals that have rested, oldest first, until the frame's time is used.
inline void Frame()
{
    if (g_known.empty()) return;
    g_frame++;
    static const int64_t limit = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return int64_t(double(f.QuadPart) * MsPerFrame / 1000.0); }();
    const int64_t start = Now();
    int64_t now = start;
    while (!g_waiting.empty() && now - start < limit)
    {
        const Waiting w = g_waiting.front();
        Decal& d = g_known[w.decal];
        const bool alive = d.disp && d.life == w.life;
        if (alive && g_frame - d.madeIn < RestFrames) break;        // the ones behind it are younger
        g_waiting.pop_front();
        if (!alive || g_full || g_inUse > MostFragmentsAhead || (At<uint8_t>(DecalAt(w.decal), DecalFlags) & (FlagCut | FlagOutside))) continue;
        int vertices = 0, indices = 0;
        g_real.counts(d.disp, w.decal, &vertices, &indices);
        d.cutAhead = (At<uint8_t>(DecalAt(w.decal), DecalFlags) & FlagCut) != 0;
        d.cutFrom = CutInputs(w.decal);
        CountFragments(w.decal);
        g_totals.ahead++;
        const int64_t end = Now();
        g_totals.aheadTicks += end - now;
        now = end;
    }
}

// ---------------------------------------------------------------- installing

struct Replaced { size_t slot, rva; void* ours; };
inline const Replaced (&Table())[4]
{
    static const Replaced table[4] = { { SlotDestroy, RvaDestroy, reinterpret_cast<void*>(&Destroy) }, { SlotAdd, RvaAdd, reinterpret_cast<void*>(&Add) },
                                       { SlotRemove, RvaRemove, reinterpret_cast<void*>(&Remove) }, { SlotCounts, RvaCounts, reinterpret_cast<void*>(&Counts) } };
    return table;
}
// The functions the table's entries lead to, as they begin in the known build.
// The clip's hold the size of a shadow and the place of the array; the planes' loop the place of the planes.
struct Begin { size_t rva; unsigned char code[16]; };
inline const Begin Begins[] = {
    { RvaDestroy, { 0x48, 0x89, 0x6C, 0x24, 0x20, 0x56, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0xEA, 0x48, 0x8B, 0xF1, 0xF6 } },
    { RvaAdd, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57 } },
    { RvaRemove, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x0F } },
    { RvaCounts, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48 } },
    { RvaFreeFragments, { 0x48, 0x89, 0x5C, 0x24, 0x20, 0x55, 0x41, 0x54, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x0F, 0xB7 } },
    { RvaClip, { 0x48, 0x83, 0xEC, 0x48, 0x0F, 0xB7, 0xC2, 0x48, 0x69, 0xD0, 0x60, 0x01, 0x00, 0x00, 0x48, 0x8B } },
    { 0x14D930, { 0x3B, 0xB7, 0xF8, 0x00, 0x00, 0x00, 0x0F, 0x83, 0xC5, 0x00, 0x00, 0x00, 0x49, 0x8D, 0xBF, 0x2C } },
};

inline void** Virtuals(unsigned char* engine) { return reinterpret_cast<void**>(engine + RvaVirtuals); }

// nullptr when the table and its functions are the known build's, else why not.
inline const char* CheckSites(unsigned char* engine)
{
    for (const Replaced& r : Table())
        if (Virtuals(engine)[r.slot] != engine + r.rva) return "the displacements' virtual functions differ from the known build (or are already replaced)";
    for (const Begin& b : Begins)
        if (memcmp(engine + b.rva, b.code, sizeof b.code)) return "a displacement shadow function differs from the known build";
    return nullptr;
}

// Decals made before are not known: they are cut on demand.
inline bool Hook(unsigned char* engine)
{
    g_engine = engine;
    g_real = { reinterpret_cast<DestroyFn>(engine + RvaDestroy), reinterpret_cast<AddFn>(engine + RvaAdd), reinterpret_cast<RemoveFn>(engine + RvaRemove),
               reinterpret_cast<CountsFn>(engine + RvaCounts), reinterpret_cast<RemoveFn>(engine + RvaFreeFragments) };
    g_known.assign(Handles, {});
    g_inUse = 0;
    g_waiting.clear();
    g_full = false;
    for (const Replaced& r : Table())
        if (!enginepatch::WriteCode(&Virtuals(engine)[r.slot], &r.ours, sizeof r.ours)) return false;
    return true;
}

// nullptr when the table is the engine's again, else why not (an entry that is no longer ours is left).
inline const char* Unhook(unsigned char* engine)
{
    const char* why = nullptr;
    for (const Replaced& r : Table())
    {
        const void* const original = engine + r.rva;
        const char* const here = enginepatch::RestoreWhy(enginepatch::RestoreCode(reinterpret_cast<unsigned char*>(&Virtuals(engine)[r.slot]), &r.ours, &original, sizeof original),
                                                         "a displacement's virtual function was replaced by another module since");
        if (!why) why = here;
    }
    g_waiting.clear();
    if (!why) std::vector<Decal>().swap(g_known);       // an entry left in place still reads it
    return why;
}
}   // namespace dispshadow::ahead
