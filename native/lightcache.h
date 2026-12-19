// Static lighting for a light cache entry (engine.dll AddStaticLighting, lightcache.cpp).
//
// GMod snaps light cache entries to an 8 x 8 x 16 unit grid (the reference uses 32 x 32 x 128),
// so moving props, vehicles, NPCs and models make new entries all the time, and each new
// entry walks every world light of the map. For each light the engine re-reads the
// r_lightcache_zbuffercache convar and calls AddWorldLightToLightingState, which then throws
// most lights away because the entry cannot see their cluster.
//
// This does the same walk with the visibility test inline: a light the entry cannot see costs
// a few loads instead of a call. Every light that passes goes to the engine's own functions,
// in the same order and with the same arguments, so the lighting state comes out the same.
// When the z-buffer convar is on, or the entry has no visibility row, the engine's own code
// runs (through a trampoline): those are the cases where its per-light work differs.
//
// Which lights to visit comes from an index built once per map: plain lights grouped by the
// visibility cluster they sit in, plus the lights every entry has to see (sky lights and
// lightstyle lights). An entry then reads one bit per cluster that holds lights instead of a
// record per light. The index only selects: each selected light goes through the same checks
// as before, read from the engine's own records. It is keyed on the light array's address,
// its count and its first and last records (compared on every call), so a new map gets a new index.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <vector>

namespace lightcache
{
constexpr size_t RvaFn = 0x1DEA00;          // AddStaticLighting(cache, origin, pVis, bStaticProp, bAddedLeafAmbientCube)
constexpr size_t RvaFnLen = 0x3BB;
constexpr size_t RvaAddLight = 0x1DF140;    // AddWorldLightToLightingState
constexpr size_t RvaAddLightReject = 0xF2;  // its skylight and visibility rejection, mirrored here
constexpr size_t RvaInBox = 0x1E2F10;       // LightIntensityAndDirectionInBox
constexpr size_t RvaWorldBrush = 0x8ABBC8;  // host_state.worldbrush
constexpr size_t RvaZbufCvar = 0x8B38B8;    // r_lightcache_zbuffercache
constexpr size_t RvaStyleFrames = 0x7E4150; // d_lightstylenumframes
constexpr uint64_t HashFn = 0x564e21095c675d6eull, HashReject = 0x4c75a76b5d1b1741ull, HashInBox = 0x65a9add8cbbaaf76ull;
inline const unsigned char Entry[5] = { 0x4C, 0x89, 0x44, 0x24, 0x18 };   // mov [rsp+18h], r8

// dworldlight_t (88 bytes) and the light cache fields the function writes.
constexpr size_t WlSize = 0x58, WlCluster = 0x24, WlType = 0x28, WlStyle = 0x2C, WlFlags = 0x4C;
constexpr int EmitSkylight = 3, LightNoOcclusionIgnoreStyle = 9;

using AddLightFn = const uint8_t* (*)(const char* wl, void* zbuf, void* state, void* info, const float* origin, const uint8_t* vis, bool dynamic, bool ignoreVis, bool ignoreVisTest);
using InBoxFn = float (*)(const char* wl, void* zbuf, const float* origin, const float* mins, const float* maxs, int flags, float* dir);
using OrigFn = void (*)(char* cache, const float* origin, const uint8_t* vis, bool staticProp, bool addedLeafAmbient);

inline unsigned char* g_engine;
inline AddLightFn g_addLight;
inline InBoxFn g_inBox;
inline OrigFn g_orig;   // trampoline: the engine's own function

inline uint64_t Fnv(const unsigned char* p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

inline const char* CheckSite(const unsigned char* engine)
{
    if (Fnv(engine + RvaFn, RvaFnLen) != HashFn) return "light cache static lighting differs from the known build (or is already rewritten)";
    if (Fnv(engine + RvaAddLight, RvaAddLightReject) != HashReject) return "world light rejection differs from the known build";
    if (Fnv(engine + RvaInBox, 32) != HashInBox) return "light-in-box function differs from the known build";
    return nullptr;
}

// One axis of the cache entry's box, as the engine computes it: the absolute coordinate is
// truncated, shifted down, complemented for negative (and NaN) coordinates, shifted back.
inline float GridMin(float v, int shift)
{
    float a; uint32_t bits; memcpy(&bits, &v, 4); bits &= 0x7FFFFFFF; memcpy(&a, &bits, 4);
    int i = static_cast<int>(a) >> shift;
    if (!(v >= 0.0f)) i = ~i;
    return static_cast<float>(static_cast<int>(static_cast<uint32_t>(i) << shift));
}

struct Index
{
    const char* lights; int n; uint64_t fingerprint;
    char edges[4 * WlSize];      // copies of the first two and last two records
    std::vector<int> clusters;   // clusters holding plain lights, ascending
    std::vector<int> start;      // lights of clusters[k]: byCluster[start[k] .. start[k+1])
    std::vector<int> byCluster;  // light numbers, ascending within a cluster
    std::vector<uint64_t> always;   // sky and lightstyle lights: one bit per light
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

inline bool Matches(const Index* x, const char* lights, int n)
{
    return x && x->lights == lights && x->n == n && SameEdges(x, lights, n) && x->fingerprint == Fingerprint(lights, n);
}

// The index of a light array; reads nothing but the array. Any thread.
inline Index* BuildIndex(const char* lights, int n)
{
    auto* x = new Index{ lights, n, Fingerprint(lights, n) };
    x->always.assign((size_t(n) + 63) / 64, 0);
    Edges(lights, n, x->edges);
    std::vector<std::pair<int, int>> plain;   // (cluster, light)
    for (int i = 0; i < n; i++)
    {
        const char* wl = lights + size_t(i) * WlSize;
        const int cluster = *reinterpret_cast<const int*>(wl + WlCluster);
        if (*reinterpret_cast<const int*>(wl + WlStyle) != 0 || *reinterpret_cast<const int*>(wl + WlType) == EmitSkylight) x->always[size_t(i) >> 6] |= 1ull << (i & 63);
        else if (cluster >= 0) plain.push_back({ cluster, i });   // a plain light without a cluster is never seen
    }
    std::sort(plain.begin(), plain.end());
    for (size_t j = 0; j < plain.size(); j++)
    {
        if (x->clusters.empty() || x->clusters.back() != plain[j].first) { x->clusters.push_back(plain[j].first); x->start.push_back(int(j)); }
        x->byCluster.push_back(plain[j].second);
    }
    x->start.push_back(int(plain.size()));
    return x;
}

// The index for the current light array. Built once per map; an index is never freed, since
// another thread can still be reading it (one per map loaded, a few bytes per light).
inline const Index* IndexFor(const char* lights, int n)
{
    Index* x = g_index.load(std::memory_order_acquire);
    if (x && x->lights == lights && x->n == n && SameEdges(x, lights, n)) return x;
    AcquireSRWLockExclusive(&g_indexLock);
    x = g_index.load(std::memory_order_acquire);
    if (!Matches(x, lights, n))
    {
        x = BuildIndex(lights, n);
        g_index.store(x, std::memory_order_release);
        g_indexBuilds.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_indexLock);
    return x;
}

// The lights an entry with visibility row `vis` visits, as one bit per light (ascending order is
// the engine's order): the lights every entry sees plus those in the clusters the row shows.
inline void SelectLights(const Index& x, const uint8_t* vis, std::vector<uint64_t>& bits)
{
    bits.assign(x.always.begin(), x.always.end());
    for (size_t k = 0; k < x.clusters.size(); k++)
    {
        const int c = x.clusters[k];
        if (vis[c >> 3] & (1 << (c & 7)))
            for (int j = x.start[k]; j < x.start[k + 1]; j++) bits[size_t(x.byCluster[j]) >> 6] |= 1ull << (x.byCluster[j] & 63);
    }
}

// The same lights as a list of light numbers, ascending.
inline void ListLights(const std::vector<uint64_t>& bits, std::vector<int>& out)
{
    out.clear();
    for (size_t w = 0; w < bits.size(); w++)
        for (uint64_t m = bits[w]; m; m &= m - 1)
        {
            unsigned long b; _BitScanForward64(&b, m);
            out.push_back(int(w * 64 + b));
        }
}

// Prepared visit lists (engine/lightprep.h): the lights an entry with this visibility row visits, as
// ListLights would give them for the engine's light array (`lights`, `n`). nullptr when there is none;
// then the lights are selected here. Set by the load layer, read on the game thread.
using PreparedFn = const int* (*)(const char* lights, int n, const uint8_t* vis, int& count);
inline PreparedFn g_prepared;

// What the entries cost during a load (game thread; `g_timed` is on while a load runs).
inline std::atomic<bool> g_timed;
inline std::atomic<uint64_t> g_calls, g_preparedHits, g_ticks;
inline uint64_t Ticks() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return uint64_t(t.QuadPart); }

inline void Walk(char* cache, const float* origin, const uint8_t* vis, bool staticProp, bool addedLeafAmbient)
{
    const char* cvar = *reinterpret_cast<char**>(g_engine + RvaZbufCvar);
    const char* str = *reinterpret_cast<char* const*>(cvar + 0x78);
    if ((str && *str) || *reinterpret_cast<const int*>(cvar + 0x58) || !vis)
    {
        g_orig(cache, origin, vis, staticProp, addedLeafAmbient);
        return;
    }
    *reinterpret_cast<int*>(cache + 0x60) = 0;          // m_StaticLightingState.numlights
    *reinterpret_cast<uint8_t*>(cache + 0x10) = 0;      // m_LightingStateHasSkylight
    if (!staticProp)
    {
        *reinterpret_cast<uint32_t*>(cache + 0x1E8) &= ~3u;
        memset(cache + 0x1F0, 0, 16);                   // m_pLightstyles
    }
    const char* wb = *reinterpret_cast<char**>(g_engine + RvaWorldBrush);
    const int n = *reinterpret_cast<const int*>(wb + 0x128);
    const char* lights = *reinterpret_cast<char* const*>(wb + 0x130);
    const int* styleFrames = reinterpret_cast<const int*>(g_engine + RvaStyleFrames);
    if (n <= 0) return;

    // The lights to visit in ascending order, the engine's order: prepared for this row, or selected now.
    const Index* x = IndexFor(lights, n);
    int preparedCount = 0;
    const int* prepared = g_prepared ? g_prepared(lights, n, vis, preparedCount) : nullptr;
    thread_local std::vector<uint64_t> bits;
    if (prepared) g_preparedHits.fetch_add(1, std::memory_order_relaxed);
    else SelectLights(*x, vis, bits);

    auto visit = [&](int i)
    {
        const char* wl = lights + size_t(i) * WlSize;
        if (addedLeafAmbient && (wl[WlFlags] & 1)) return;
        const int style = *reinterpret_cast<const int*>(wl + WlStyle);
        if (style == 0)
        {
            const int cluster = *reinterpret_cast<const int*>(wl + WlCluster);
            if (*reinterpret_cast<const int*>(wl + WlType) != EmitSkylight &&
                (cluster < 0 || !(vis[cluster >> 3] & (1 << (cluster & 7)))))
                return;   // AddWorldLightToLightingState would return here, changing nothing
            g_addLight(wl, nullptr, cache + 0x18, cache, origin, vis, false, false, false);
            return;
        }
        if (staticProp) return;
        const int64_t byte = int64_t(style) >> 3;
        const int bit = style & 7;
        if (static_cast<uint8_t>(cache[0x1F0 + byte]) & (1 << bit)) return;
        float mins[3] = { GridMin(origin[0], 3), GridMin(origin[1], 3), GridMin(origin[2], 4) };
        float maxs[3] = { mins[0] + 8.0f, mins[1] + 8.0f, mins[2] + 16.0f };
        float dir[3] = { 0, 0, 0 };
        if (g_inBox(wl, nullptr, origin, mins, maxs, LightNoOcclusionIgnoreStyle, dir) > 0.0f)
        {
            *reinterpret_cast<uint32_t*>(cache + 0x1E8) |= styleFrames[style] > 1 ? 2u : 1u;
            cache[0x1F0 + byte] = static_cast<char>(static_cast<uint8_t>(cache[0x1F0 + byte]) | (1 << bit));
        }
    };
    if (prepared)
        for (int k = 0; k < preparedCount; k++) visit(prepared[k]);
    else
        for (size_t w = 0; w < bits.size(); w++)
            for (uint64_t m = bits[w]; m; m &= m - 1)
            {
                unsigned long b; _BitScanForward64(&b, m);
                visit(int(w * 64 + b));
            }
}

// The hooked function: the walk above, timed while a load runs.
inline void Fast(char* cache, const float* origin, const uint8_t* vis, bool staticProp, bool addedLeafAmbient)
{
    if (!g_timed.load(std::memory_order_relaxed)) { Walk(cache, origin, vis, staticProp, addedLeafAmbient); return; }
    const uint64_t t = Ticks();
    Walk(cache, origin, vis, staticProp, addedLeafAmbient);
    g_ticks.fetch_add(Ticks() - t, std::memory_order_relaxed);
    g_calls.fetch_add(1, std::memory_order_relaxed);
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

// mem: 48 executable bytes within 2 GiB of the engine (jump to Fast, then the trampoline).
inline bool HookSite(unsigned char* engine, unsigned char* mem)
{
    g_engine = engine;
    g_addLight = reinterpret_cast<AddLightFn>(engine + RvaAddLight);
    g_inBox = reinterpret_cast<InBoxFn>(engine + RvaInBox);
    unsigned char* tramp = mem + 16;   // the 5 original bytes, then jmp [rip] to the rest
    memcpy(tramp, Entry, 5);
    tramp[5] = 0xFF; tramp[6] = 0x25; memset(tramp + 7, 0, 4);
    void* rest = engine + RvaFn + 5; memcpy(tramp + 11, &rest, 8);
    g_orig = reinterpret_cast<OrigFn>(tramp);
    mem[0] = 0xFF; mem[1] = 0x25; memset(mem + 2, 0, 4);
    void* fn = reinterpret_cast<void*>(&Fast); memcpy(mem + 6, &fn, 8);
    FlushInstructionCache(GetCurrentProcess(), mem, 48);
    unsigned char jmp[5] = { 0xE9 };
    int rel = static_cast<int>(mem - (engine + RvaFn + 5)); memcpy(jmp + 1, &rel, 4);
    return Write(engine + RvaFn, jmp, 5);
}

inline bool Unhook(unsigned char* engine) { return Write(engine + RvaFn, Entry, 5); }
}
