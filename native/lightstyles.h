// Lightstyle lighting for a light cache entry, inside the light cache lookup (engine.dll rva
// 1E3290, LightcacheGetDynamic in lightcache.cpp, with ComputeLightStyles inlined).
//
// Every lookup that asks for lightstyle lighting (models ask with flags 0xF) on a new entry,
// or on an entry whose styles changed, walks every world light of the map: it skips lights
// with style 0 and lights whose style the entry does not use, and hands the rest to
// AddWorldLightToLightingState. GMod's 8 x 8 x 16 grid makes new entries all the time, so on a
// map with thousands of lights this walk is most of the lookup's own time, while only a few
// dozen lights have a style at all.
//
// The rewrite visits only the lights with a style, in ascending order (the engine's order),
// from a list built once per map. The list only selects: each light goes through the same
// test against the entry's style bits, the visibility row is fetched the same lazy way
// (CM_LeafCluster, CM_ClusterPVS at the first light that passes) and the same calls are made
// with the same arguments. The list is keyed on the light array's address, its count and its
// first and last records (compared on every call), so a new map gets a new list.
//
// The loop is replaced in place: a jump at rva 1E36A3 (the first instruction of the inlined
// walk) goes to a stub that calls Fast(entry=rbx, pVis=rbp, leaf=[rsp+54h], info=rsp+78h),
// puts the visibility row back in rbp and continues at rva 1E3793, where the walk ends. The
// registers the code after it reads (rbx, rbp, rdi = 0, rsi, r13) hold what the engine's walk
// leaves in them.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

namespace lightstyles
{
constexpr size_t RvaFn = 0x1E3290, RvaFnLen = 0x7D1;   // the light cache lookup
constexpr size_t RvaSite = 0x1E36A3;                    // mov r9,[host_state.worldbrush]: the walk starts
constexpr size_t RvaResume = 0x1E3793;                  // mov eax,[r_framecount]: the walk is done
constexpr size_t RvaAddLight = 0x1DF140;                // AddWorldLightToLightingState
constexpr size_t RvaLeafCluster = 0x189DC0, RvaClusterPvs = 0x189850;
constexpr size_t RvaWorldBrush = 0x8ABBC8;              // host_state.worldbrush
constexpr uint64_t HashFn = 0x2a551458ea8adab7ull;
inline const unsigned char SiteCode[5] = { 0x4C, 0x8B, 0x0D, 0x1E, 0x85 };

constexpr size_t WlSize = 0x58, WlStyle = 0x2C;
constexpr size_t EntryState = 0x88, EntryStateLen = 0x4C, EntryStyles = 0x1F0, EntryOrigin = 0x200;

using AddLightFn = const uint8_t* (*)(const char* wl, void* zbuf, void* state, void* info, const float* origin, const uint8_t* vis, bool dynamic, bool ignoreVis, bool ignoreVisTest);
using LeafClusterFn = int (*)(int leaf);
using ClusterPvsFn = const uint8_t* (*)(int cluster);

inline unsigned char* g_engine;
inline AddLightFn g_addLight;
inline LeafClusterFn g_leafCluster;
inline ClusterPvsFn g_clusterPvs;

inline uint64_t Fnv(const unsigned char* p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

inline const char* CheckSite(const unsigned char* engine)
{
    if (Fnv(engine + RvaFn, RvaFnLen) != HashFn) return "light cache lookup differs from the known build (or is already rewritten)";
    return nullptr;
}

// The lights that have a style, ascending, for one light array.
struct Lit { int light, style; };
struct Index
{
    const char* lights; int n; uint64_t fingerprint;
    char edges[4 * WlSize];   // copies of the first two and last two records
    std::vector<Lit> lit;
};
inline std::atomic<Index*> g_index;
inline SRWLOCK g_indexLock = SRWLOCK_INIT;
inline std::atomic<uint64_t> g_indexBuilds;

inline uint64_t Fingerprint(const char* lights, int n)
{
    const size_t k = size_t(n < 8 ? n : 8) * WlSize;
    uint64_t h = Fnv(reinterpret_cast<const unsigned char*>(lights), k);
    return h ^ (Fnv(reinterpret_cast<const unsigned char*>(lights) + size_t(n) * WlSize - k, k) * 31) ^ uint64_t(n);
}

inline void Edges(const char* lights, int n, char* out)
{
    const int a = n < 2 ? n : 2;
    memset(out, 0, 4 * WlSize);
    memcpy(out, lights, size_t(a) * WlSize);
    memcpy(out + 2 * WlSize, lights + size_t(n - a) * WlSize, size_t(a) * WlSize);
}

inline bool SameEdges(const Index* x, const char* lights, int n)
{
    char now[4 * WlSize];
    Edges(lights, n, now);
    return !memcmp(now, x->edges, sizeof now);
}

// Built once per map; a list is never freed, since another thread can still be reading it.
inline const Index* IndexFor(const char* lights, int n)
{
    Index* x = g_index.load(std::memory_order_acquire);
    if (x && x->lights == lights && x->n == n && SameEdges(x, lights, n)) return x;
    AcquireSRWLockExclusive(&g_indexLock);
    x = g_index.load(std::memory_order_acquire);
    if (!(x && x->lights == lights && x->n == n && SameEdges(x, lights, n) && x->fingerprint == Fingerprint(lights, n)))
    {
        x = new Index{ lights, n, Fingerprint(lights, n) };
        Edges(lights, n, x->edges);
        for (int i = 0; i < n; i++)
        {
            const int style = *reinterpret_cast<const int*>(lights + size_t(i) * WlSize + WlStyle);
            if (style != 0) x->lit.push_back({ i, style });
        }
        g_index.store(x, std::memory_order_release);
        g_indexBuilds.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_indexLock);
    return x;
}

// The inlined walk: clears the entry's lightstyle lighting state and the info's light count,
// then adds every world light whose style the entry uses. Returns the visibility row (rbp).
inline const uint8_t* Fast(char* entry, const uint8_t* vis, int leaf, char* info)
{
    memset(entry + EntryState, 0, EntryStateLen);
    *reinterpret_cast<int*>(info + 0x10) = 0;
    const char* wb = *reinterpret_cast<char**>(g_engine + RvaWorldBrush);
    const int n = *reinterpret_cast<const int*>(wb + 0x128);
    if (n <= 0) return vis;
    const char* lights = *reinterpret_cast<char* const*>(wb + 0x130);
    const Index* x = IndexFor(lights, n);
    for (const Lit& l : x->lit)
    {
        if (!(static_cast<uint8_t>(entry[EntryStyles + (int64_t(l.style) >> 3)]) & (1 << (l.style & 7)))) continue;
        if (!vis) vis = g_clusterPvs(g_leafCluster(leaf));
        g_addLight(lights + size_t(l.light) * WlSize, nullptr, entry + EntryState, info, reinterpret_cast<const float*>(entry + EntryOrigin), vis, false, false, false);
    }
    return vis;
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

// mem: 56 executable bytes within 2 GiB of the engine.
inline bool HookSite(unsigned char* engine, unsigned char* mem)
{
    g_engine = engine;
    g_addLight = reinterpret_cast<AddLightFn>(engine + RvaAddLight);
    g_leafCluster = reinterpret_cast<LeafClusterFn>(engine + RvaLeafCluster);
    g_clusterPvs = reinterpret_cast<ClusterPvsFn>(engine + RvaClusterPvs);
    static const unsigned char stub[40] = {
        0x48, 0x8B, 0xCB,                     // mov rcx,rbx          entry
        0x48, 0x8B, 0xD5,                     // mov rdx,rbp          visibility row (or null)
        0x44, 0x8B, 0x44, 0x24, 0x54,         // mov r8d,[rsp+54h]    leaf
        0x4C, 0x8D, 0x4C, 0x24, 0x78,         // lea r9,[rsp+78h]     LightingStateInfo_t
        0x48, 0x83, 0xEC, 0x20,               // sub rsp,20h          (rsp is 16-aligned here)
        0xFF, 0x15, 0x0E, 0x00, 0x00, 0x00,   // call [rip+14] -> Fast
        0x48, 0x83, 0xC4, 0x20,               // add rsp,20h
        0x48, 0x8B, 0xE8,                     // mov rbp,rax
        0xFF, 0x25, 0x09, 0x00, 0x00, 0x00,   // jmp [rip+9] -> resume
        0xCC };
    memcpy(mem, stub, sizeof stub);
    void* fn = reinterpret_cast<void*>(&Fast); memcpy(mem + 40, &fn, 8);
    void* back = engine + RvaResume; memcpy(mem + 48, &back, 8);
    FlushInstructionCache(GetCurrentProcess(), mem, 56);
    unsigned char jmp[5] = { 0xE9 };
    int rel = static_cast<int>(mem - (engine + RvaSite + 5)); memcpy(jmp + 1, &rel, 4);
    return Write(engine + RvaSite, jmp, 5);
}

inline bool Unhook(unsigned char* engine) { return Write(engine + RvaSite, SiteCode, 5); }
}
