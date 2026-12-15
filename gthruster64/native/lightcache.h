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
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>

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

inline void Fast(char* cache, const float* origin, const uint8_t* vis, bool staticProp, bool addedLeafAmbient)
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
    for (int i = 0; i < n; i++)
    {
        const char* wl = lights + size_t(i) * WlSize;
        if (addedLeafAmbient && (wl[WlFlags] & 1)) continue;
        const int style = *reinterpret_cast<const int*>(wl + WlStyle);
        if (style == 0)
        {
            const int cluster = *reinterpret_cast<const int*>(wl + WlCluster);
            if (*reinterpret_cast<const int*>(wl + WlType) != EmitSkylight &&
                (cluster < 0 || !(vis[cluster >> 3] & (1 << (cluster & 7)))))
                continue;   // AddWorldLightToLightingState would return here, changing nothing
            g_addLight(wl, nullptr, cache + 0x18, cache, origin, vis, false, false, false);
            continue;
        }
        if (staticProp) continue;
        const int64_t byte = int64_t(style) >> 3;
        const int bit = style & 7;
        if (static_cast<uint8_t>(cache[0x1F0 + byte]) & (1 << bit)) continue;
        float mins[3] = { GridMin(origin[0], 3), GridMin(origin[1], 3), GridMin(origin[2], 4) };
        float maxs[3] = { mins[0] + 8.0f, mins[1] + 8.0f, mins[2] + 16.0f };
        float dir[3] = { 0, 0, 0 };
        if (g_inBox(wl, nullptr, origin, mins, maxs, LightNoOcclusionIgnoreStyle, dir) > 0.0f)
        {
            *reinterpret_cast<uint32_t*>(cache + 0x1E8) |= styleFrames[style] > 1 ? 2u : 1u;
            cache[0x1F0 + byte] = static_cast<char>(static_cast<uint8_t>(cache[0x1F0 + byte]) | (1 << bit));
        }
    }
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
