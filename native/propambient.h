// Static prop ambient lighting on several threads (engine.dll ComputeAmbientFromSphericalSamples, lightcache.cpp).
//
// CStaticPropMgr::PrecacheLighting (224CA0) makes a light cache entry per static prop. With the ambient mode the
// engine runs for static props (the convar at 8B3678 set to 3), the entry's ambient cube comes from 1E04C0: it casts
// one ray per direction of the sample table (162 directions at 4F7C80, count at 4F531C, each 57016.32 units long)
// through R_LightVec (EA8E0), scales each hit by the surface material's reflectivity (or takes the sky light for sky
// surfaces) and folds the samples into the six faces of the cube. In the load profile of 2026-12-20
// (rp_paralake_city_v6, 16,305 entries) that was 3.9 s of the 7.8 s step after "PrecacheLighting - start": 1E4D40
// -> 1E04C0 -> EA8E0 -> the BSP walk EB4D0.
//
// The rays are independent. This runs them on pool threads before the engine's own function, which then runs as
// it is (through a trampoline) and gets each ray's result from the batch instead of tracing it: its call of
// R_LightVec at 1E0602 goes to Serve, which answers a call only when the start and end are bitwise the ones the
// batch traced, in order, and calls R_LightVec itself otherwise. 1E04C0 passes its own origin argument as the start
// (1E05E2 mov rcx, r14; r14 is the origin from entry) and builds the end on its stack, so the start pointer is the
// one Ambient was given and the end is compared by value. Reflectivity (a material call), the sky light and
// the cube arithmetic stay the engine's own, on the calling thread.
//
// What R_LightVec touches besides its own stack, read from the code (RVAs):
//  - EA8E0: the profiler counter "R_LightVec" (a racy count only; its one-time setup is a thread-safe static that
//    the first ray of every batch, run on the calling thread, has done), the trace counter 7E1A38 (below), the
//    light-trace debug convar at 7E0048 (drawing debug lines is not thread-safe: the batch is not used while it is on);
//  - EB4D0 / EA4C0 / E9F20 / E9C60: the world's nodes, leaves, surfaces, texinfos and lightmap samples, read only;
//    the lightstyle table 7E3D50, read only; the "hit surface has no samples" warning count 7E0118 and ConMsg, from
//    pool threads unsafe: the count is held at its limit while the batch runs, so those (at most ten) warnings are
//    not printed for rays traced in a batch;
//  - EA4C0 marks each displacement's surface (+24h) with the trace counter so a trace lists a displacement once.
//    Two traces at once would share the counter and the marks, so the check is replaced (Leaf below): the trace's
//    own list is searched instead, which is the same set the marks describe. The marks are no longer written; the
//    only other user, the shadow projection (1499F0 and its callers), checks them against its own fresh counter
//    value, which an unwritten mark cannot match. After a batch the counter is set to the value the serial calls
//    would have left, so it never goes back to a value a mark holds;
//  - D6D80 (CDispInfo::TestRay), the collision tree walk 19B970 and D2BC0: stack data and read-only trees, plus
//    IMaterialSystem::GetNumSortIDs and GetLightmapPageSize (slots 0x2E8, 0x2F8), which read the lightmap layout
//    that is fixed while a map loads (stock and our material system alike).
// While the loading screen is up (engine byte 7E22B4) the rays go to pool threads: no frame runs then, and the engine is
// blocked in PrecacheLighting. In the game a prop that is lit for the first time gets its entry while a view is drawn, and
// the same batch goes to the frame helpers (g_team), which are there at once and leave the other cores to the frame.
// Nothing changes the world's data while the engine waits in 1E04C0, in a load or in a frame.
// Only the entry jump stays in all session; the leaf step and the ray call site are written when the first batch is about
// to run (WriteSites). With the frame helpers they stay, as the leaf step lists the same displacements; without them the
// first frame after the load puts them back (EndLoad).
#pragma once
#include <windows.h>
#include <immintrin.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>

#include "core/g64core.h"
#include "engine/patch.h"

namespace propambient
{
constexpr size_t RvaAmbient = 0x1E04C0, AmbientLen = 0x37B;        // ComputeAmbientFromSphericalSamples(origin, cube)
constexpr size_t RvaRayCall = 0x1E0602;                             // its call of R_LightVec
constexpr size_t RvaLightVec = 0xEA8E0, LightVecLen = 0x53F;
constexpr size_t RvaLeaf = 0xEA4C0, LeafLen = 0x219;                // R_LightVec's leaf step
constexpr size_t RvaLeafMark = 0xEA548, LeafMarkLen = 0x25;         // its displacement mark check and list add
constexpr size_t RvaNoSamples = 0xE9C60, NoSamplesLen = 0x2B7;      // lightmap sample read, warns about surfaces without samples
constexpr size_t RvaVectorInsert = 0x1EBC0;                         // CUtlVector<IDispInfo*>::InsertBefore(index, const T*)
constexpr size_t RvaSampleCount = 0x4F531C, RvaSampleDirs = 0x4F7C80, RvaRayLength = 0x3CAD9C;
constexpr size_t RvaTraceCounter = 0x7E1A38, RvaNoSampleWarnings = 0x7E0118, RvaTraceDebugCvar = 0x7E0048, RvaLoading = 0x7E22B4;
constexpr int NoSampleWarningLimit = 10;                            // E9C60 warns while its count is below this
constexpr uint64_t HashAmbient = 0x8750910afc5bc4aeull, HashLightVec = 0xfed868110f9d322cull, HashLeaf = 0x91b02d8b0cf8d0c4ull,
                   HashNoSamples = 0x0e5f491dd60b24bbull;   // FNV-1a of each whole function in the December 2026 build

inline const unsigned char AmbientEntry[11] = { 0x48, 0x8B, 0xC4, 0x48, 0x89, 0x70, 0x10, 0x48, 0x89, 0x78, 0x18 };   // mov rax,rsp; mov [rax+10h],rsi; mov [rax+18h],rdi
inline const unsigned char RayCall[5] = { 0xE8, 0xD9, 0xA2, 0xF0, 0xFF };                                             // call EA8E0
inline const unsigned char LeafMark[LeafMarkLen] = {
    0x8B, 0x0D, 0xEA, 0x74, 0x6F, 0x00,                      // mov ecx, [7E1A38]
    0x39, 0x48, 0x24,                                        // cmp [rax+24h], ecx
    0x74, 0x1A,                                              // jz EA56D
    0x89, 0x48, 0x24,                                        // mov [rax+24h], ecx
    0x4C, 0x8D, 0x84, 0x24, 0x90, 0x00, 0x00, 0x00,          // lea r8, [rsp+90h]          (the displacement)
    0x48, 0x8D, 0x8B, 0x88, 0x00, 0x00, 0x00,                // lea rcx, [rbx+88h]         (the trace's displacement list)
    0x8B, 0x51, 0x10,                                        // mov edx, [rcx+10h]
    0xE8, 0x53, 0x46, 0xF3, 0xFF };                          // call 1EBC0

using AmbientFn = void (*)(const float* origin, float* cube);
using LightVecFn = void* (*)(const float* start, const float* end, uint64_t flag, float* color, void* a, void* b, void* c, void* d);
using InsertFn = int (*)(void* list, int index, void* const* element);
using ParentFn = void* (*)(void* disp);

inline unsigned char* g_engine;
inline AmbientFn g_orig;          // trampoline: the engine's own 1E04C0
inline LightVecFn g_lightVec;
inline InsertFn g_insert;

// Counters for the report: batches run, rays traced on pool threads, rays the engine traced itself while a batch
// was active (a mismatch), time spent in batches.
inline std::atomic<uint64_t> g_batches{0}, g_pooledRays{0}, g_missedRays{0}, g_batchTicks{0};

template <class T> inline T& At(unsigned char* base, size_t rva) { return *reinterpret_cast<T*>(base + rva); }

inline uint64_t Fnv(const unsigned char* p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// nullptr when every patched or relied-on function is the known build, else why not.
inline const char* CheckSite(const unsigned char* engine)
{
    if (Fnv(engine + RvaAmbient, AmbientLen) != HashAmbient) return "ambient sampling differs from the known build (or is already patched)";
    if (Fnv(engine + RvaLightVec, LightVecLen) != HashLightVec) return "R_LightVec differs from the known build";
    if (Fnv(engine + RvaLeaf, LeafLen) != HashLeaf) return "R_LightVec's leaf step differs from the known build (or is already patched)";
    if (Fnv(engine + RvaNoSamples, NoSamplesLen) != HashNoSamples) return "lightmap sample read differs from the known build";
    return nullptr;
}

// ---- the leaf step: one entry per displacement in the trace's own list -------------------------------------------

// CUtlVector<IDispInfo*> inside the trace (R_LightVec's stack): elements at +0, count at +10h.
inline void* const* ListElements(const char* list) { return *reinterpret_cast<void* const* const*>(list); }
inline int ListCount(const char* list) { return *reinterpret_cast<const int*>(list + 0x10); }
inline void* Parent(void* disp) { return reinterpret_cast<ParentFn>((*static_cast<void***>(disp))[5])(disp); }   // IDispInfo slot 28h: the surface

// Called from the patched leaf step with the trace's list, the slot holding the displacement and its surface.
inline void AddDisplacementOnce(char* list, void* const* disp, void* surface)
{
    void* const* listed = ListElements(list);
    const int n = ListCount(list);
    for (int i = 0; i < n; i++)
        if (Parent(listed[i]) == surface) return;
    g_insert(list, n, disp);
}

// ---- the batch ------------------------------------------------------------------------------------------------------

constexpr int MaxRays = 256;
constexpr int RaysPerClaim = 4;
constexpr int TeamThreads = 4;

struct Ray
{
    float end[3];
    float color[3];
    void* surface;
};

struct Batch
{
    float origin[3];
    const float* originAt;
    int count;
    int served = 0;
    unsigned mxcsr;
    std::atomic<int> claimed{1};      // ray 0 is traced by the calling thread before the batch is shared
    std::atomic<int> done{0};
    Ray rays[MaxRays];

    void TraceRay(int i)
    {
        Ray& r = rays[i];
        r.surface = g_lightVec(origin, r.end, 0, r.color, nullptr, nullptr, nullptr, nullptr);
    }
    // Claims rays until none is left; any thread.
    void Work()
    {
        for (;;)
        {
            const int first = claimed.fetch_add(RaysPerClaim, std::memory_order_relaxed);
            if (first >= count) return;
            const int last = (std::min)(first + RaysPerClaim, count);
            for (int i = first; i < last; i++) TraceRay(i);
            done.fetch_add(last - first, std::memory_order_release);
        }
    }
};

inline thread_local Batch* t_batch;

// The frame helpers for batches in the game; null: outside a load the engine traces its rays itself.
inline const G64Core* g_team;

inline void CALLBACK Helper(PTP_CALLBACK_INSTANCE, void* p)
{
    std::unique_ptr<std::shared_ptr<Batch>> batch(static_cast<std::shared_ptr<Batch>*>(p));
    const unsigned saved = _mm_getcsr();
    _mm_setcsr((*batch)->mxcsr);      // the engine's float environment, as on the calling thread
    (*batch)->Work();
    _mm_setcsr(saved);
}

inline int Helpers()
{
    static const int n = [] { SYSTEM_INFO si; GetSystemInfo(&si); return std::clamp(static_cast<int>(si.dwNumberOfProcessors) - 2, 0, 15); }();
    return n;
}

// The engine's R_LightVec call from inside 1E04C0: answered from the batch when it asks for the next ray, as traced.
inline void* Serve(const float* start, const float* end, uint64_t flag, float* color, void* a, void* b, void* c, void* d)
{
    Batch* batch = t_batch;
    if (batch && start == batch->originAt && static_cast<uint8_t>(flag) == 0 && !a && !b && !c && !d && batch->served < batch->count)
    {
        const Ray& r = batch->rays[batch->served];
        if (!memcmp(start, batch->origin, sizeof batch->origin) && !memcmp(end, r.end, sizeof r.end))
        {
            batch->served++;
            memcpy(color, r.color, sizeof r.color);
            return r.surface;
        }
    }
    if (batch) g_missedRays.fetch_add(1, std::memory_order_relaxed);
    return g_lightVec(start, end, flag, color, a, b, c, d);
}

// The light-trace debug convar (GMod's ConVar: an int at +58h, a string override at +78h): on, or not plain zero.
inline bool TraceDebugOn(unsigned char* en)
{
    auto cvar = At<unsigned char*>(en, RvaTraceDebugCvar);
    if (!cvar) return false;
    const char* text = *reinterpret_cast<const char**>(cvar + 0x78);
    return (text && *text) || *reinterpret_cast<const int*>(cvar + 0x58) != 0;
}

inline bool BatchAllowed(unsigned char* en)
{
    const int count = At<int>(en, RvaSampleCount);
    const bool threads = At<unsigned char>(en, RvaLoading) ? Helpers() > 0 : G64HasTeam(g_team);
    return threads && !t_batch && count > 1 && count <= MaxRays && !TraceDebugOn(en);
}

// Ray 0 is done; the others on pool threads and this one.
inline void TraceOnPool(const std::shared_ptr<Batch>& batch)
{
    const int helpers = (std::min)(Helpers(), (batch->count - 1 + RaysPerClaim - 1) / RaysPerClaim - 1);
    for (int i = 0; i < helpers; i++)
    {
        auto p = new std::shared_ptr<Batch>(batch);
        if (!TrySubmitThreadpoolCallback(Helper, p, nullptr)) { delete p; break; }
    }
    batch->Work();
    for (int spin = 0; batch->done.load(std::memory_order_acquire) < batch->count; spin++)
        if (spin < 4000) _mm_pause(); else SwitchToThread();
}

// The same with the frame helpers.
inline void TraceOnTeam(Batch& batch)
{
    static const int scope = g_team->ProfId("prop light rays");
    G64ShareLoop(g_team, static_cast<uint32_t>(batch.count - 1), RaysPerClaim, TeamThreads, scope, [&batch](uint32_t from, uint32_t to, int)
    {
        for (uint32_t i = from; i < to; i++) batch.TraceRay(static_cast<int>(i) + 1);
    });
}

inline bool g_sitesWritten;   // the leaf step and the ray call are rewritten (game thread only)
inline bool g_loadSites;      // and a load used them that EndLoad has not seen the end of
inline bool WriteSites();

inline void Ambient(const float* origin, float* cube)
{
    unsigned char* en = g_engine;
    if (!BatchAllowed(en) || (!g_sitesWritten && !WriteSites()))
    {
        g_orig(origin, cube);
        return;
    }
    const bool loading = At<unsigned char>(en, RvaLoading) != 0;
    if (loading) g_loadSites = true;
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    auto batch = std::make_shared<Batch>();
    memcpy(batch->origin, origin, sizeof batch->origin);
    batch->originAt = origin;
    batch->count = At<int>(en, RvaSampleCount);
    batch->mxcsr = _mm_getcsr();
    // The end points as 1E04C0 computes them (mulss, then addss with the origin); Serve compares them bitwise.
    const float length = At<float>(en, RvaRayLength);
    const float* dirs = reinterpret_cast<const float*>(en + RvaSampleDirs);
    for (int i = 0; i < batch->count; i++)
        for (int k = 0; k < 3; k++)
        {
            float v = dirs[i * 3 + k] * length;
            v += origin[k];
            batch->rays[i].end[k] = v;
        }

    int& traceCounter = At<int>(en, RvaTraceCounter);
    int& warnings = At<int>(en, RvaNoSampleWarnings);
    const int counterBefore = traceCounter;
    batch->TraceRay(0);
    const int warningsBefore = warnings;
    if (warnings < NoSampleWarningLimit) warnings = NoSampleWarningLimit;
    batch->done.store(1, std::memory_order_relaxed);

    if (loading) TraceOnPool(batch);
    else TraceOnTeam(*batch);

    traceCounter = counterBefore + batch->count;   // what the serial calls leave, whatever the racing increments did
    warnings = warningsBefore;
    g_pooledRays.fetch_add(static_cast<uint64_t>(batch->count - 1), std::memory_order_relaxed);

    t_batch = batch.get();
    g_orig(origin, cube);
    t_batch = nullptr;
    QueryPerformanceCounter(&t1);
    g_batches.fetch_add(1, std::memory_order_relaxed);
    g_batchTicks.fetch_add(static_cast<uint64_t>(t1.QuadPart - t0.QuadPart), std::memory_order_relaxed);
}

// ---- patching ---------------------------------------------------------------------------------------------------------

inline bool Write(unsigned char* at, const void* bytes, size_t n)
{
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

inline void AbsoluteJump(unsigned char* at, const void* target)
{
    at[0] = 0xFF; at[1] = 0x25; memset(at + 2, 0, 4);
    memcpy(at + 6, &target, 8);
}

inline int Rel32(const unsigned char* from, size_t instructionLength, const unsigned char* to)
{
    return static_cast<int>(to - (from + instructionLength));
}

// Stub block layout (near the engine, StubSize bytes): jumps to Ambient, Serve and AddDisplacementOnce, then the
// trampoline into the engine's own 1E04C0 (its first 11 bytes, then a jump to the rest).
constexpr size_t StubAmbient = 0, StubServe = 16, StubLeaf = 32, StubTrampoline = 48, StubSize = 80;

// The bytes HookSite computed for each site; what Unhook and EndLoad expect to find there before writing the
// engine's bytes back.
inline unsigned char g_entryCode[5], g_rayCallCode[sizeof RayCall], g_leafCode[LeafMarkLen];

inline bool HookSite(unsigned char* engine, unsigned char* stubs)
{
    g_engine = engine;
    g_lightVec = reinterpret_cast<LightVecFn>(engine + RvaLightVec);
    g_insert = reinterpret_cast<InsertFn>(engine + RvaVectorInsert);
    AbsoluteJump(stubs + StubAmbient, reinterpret_cast<const void*>(&Ambient));
    AbsoluteJump(stubs + StubServe, reinterpret_cast<const void*>(&Serve));
    AbsoluteJump(stubs + StubLeaf, reinterpret_cast<const void*>(&AddDisplacementOnce));
    memcpy(stubs + StubTrampoline, AmbientEntry, sizeof AmbientEntry);
    AbsoluteJump(stubs + StubTrampoline + sizeof AmbientEntry, engine + RvaAmbient + sizeof AmbientEntry);
    FlushInstructionCache(GetCurrentProcess(), stubs, StubSize);
    g_orig = reinterpret_cast<AmbientFn>(stubs + StubTrampoline);

    // The leaf step: list the displacement unless the trace's list has its surface already; no mark.
    const unsigned char leaf[LeafMarkLen] = {
        0x48, 0x8D, 0x8B, 0x88, 0x00, 0x00, 0x00,               // lea rcx, [rbx+88h]
        0x48, 0x8D, 0x94, 0x24, 0x90, 0x00, 0x00, 0x00,         // lea rdx, [rsp+90h]
        0x4C, 0x8B, 0xC0,                                       // mov r8, rax
        0xE8, 0, 0, 0, 0,                                       // call AddDisplacementOnce (through the stub)
        0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,         // 8-byte nop
        0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00 };                   // 6-byte nop
    memcpy(g_leafCode, leaf, sizeof leaf);
    const int leafRel = Rel32(engine + RvaLeafMark + 18, 5, stubs + StubLeaf);
    memcpy(g_leafCode + 19, &leafRel, 4);

    g_rayCallCode[0] = 0xE8;
    const int rayRel = Rel32(engine + RvaRayCall, 5, stubs + StubServe);
    memcpy(g_rayCallCode + 1, &rayRel, 4);

    g_entryCode[0] = 0xE9;
    const int entryRel = Rel32(engine + RvaAmbient, 5, stubs + StubAmbient);
    memcpy(g_entryCode + 1, &entryRel, 4);

    // Only the entry goes in now: on its own it changes nothing. The leaf step and the call site are written before the
    // first batch (WriteSites).
    return Write(engine + RvaAmbient, g_entryCode, sizeof g_entryCode);
}

// The leaf step and the ray call site, written when a batch is about to run. Called on the game thread inside
// 1E04C0: no other thread traces then (the other threads only run batches, and the next batch starts after this
// returns). False, with nothing written, when a page could not be unprotected.
inline bool WriteSites()
{
    unsigned char* engine = g_engine;
    // a site another module rewrote since (RestoreSites left its bytes alone) is not written over: no batches then
    if (memcmp(engine + RvaLeafMark, LeafMark, sizeof LeafMark) != 0 || memcmp(engine + RvaRayCall, RayCall, sizeof RayCall) != 0) return false;
    if (!Write(engine + RvaLeafMark, g_leafCode, sizeof g_leafCode)) return false;
    if (Write(engine + RvaRayCall, g_rayCallCode, sizeof g_rayCallCode))
    {
        g_sitesWritten = true;
        return true;
    }
    Write(engine + RvaLeafMark, LeafMark, sizeof LeafMark);
    return false;
}

// The leaf step and the call site back to the engine's bytes (game thread, between frames). nullptr when both are
// restored; a site that no longer holds our bytes is left as it is.
inline const char* RestoreSites()
{
    if (!g_sitesWritten) return nullptr;
    using namespace enginepatch;
    unsigned char* engine = g_engine;
    g_sitesWritten = false;
    const char* ray = RestoreWhy(RestoreCode(engine + RvaRayCall, g_rayCallCode, RayCall, sizeof RayCall),
                                 "the ambient sampling's ray call was rewritten by another module since");
    const char* leaf = RestoreWhy(RestoreCode(engine + RvaLeafMark, g_leafCode, LeafMark, sizeof LeafMark),
                                  "R_LightVec's leaf step was rewritten by another module since");
    return ray ? ray : leaf;
}

// Once the load is over (game thread, between frames): without batches in the game, the traces the engine makes there (the
// shadow projection, the light cache of moving entities) run its own mark check again.
inline const char* EndLoad()
{
    if (!g_loadSites) return nullptr;
    g_loadSites = false;
    return G64HasTeam(g_team) ? nullptr : RestoreSites();
}

// Every site back to the engine's bytes; nullptr when all are restored, else the first reason one was not.
inline const char* Unhook(unsigned char* engine)
{
    g_engine = engine;
    g_loadSites = false;
    const char* sites = RestoreSites();
    const char* entry = enginepatch::RestoreWhy(enginepatch::RestoreCode(engine + RvaAmbient, g_entryCode, AmbientEntry, sizeof g_entryCode),
                                                "the ambient sampling's entry was rewritten by another module since");
    return entry ? entry : sites;
}
}
