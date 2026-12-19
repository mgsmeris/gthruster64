// Shadow drawing counters for engine.dll: how much render-to-texture shadow work each frame does.
//
// CShadowMgr::RenderShadows (rva 150850) walks the render queue (+C0h, count +D0h) and draws
// every queued sort order through RenderShadowList (rva 150120); m_DecalsToRender is at
// +14238h (RenderShadowList compares it with both decal caches). In the 3D skybox it runs
// once per displacement sort group and costs 0.8-1.0 ms per frame, while the main view's
// shadows stay under 0.1 ms. The hook counts calls, queued decals, non-empty sort orders and
// time, so the cause is measured before anything is changed.
//
// The first 7 bytes (mov rax,rsp; sub rsp,48h) are position independent and move to a
// trampoline unchanged. Removed by writing them back.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace shadowstat
{
constexpr size_t RvaRender = 0x150850, RvaResume = 0x150857;
constexpr size_t OffQueue = 0xC0, OffQueueCount = 0xD0, OffDecalsToRender = 0x14238;
inline const unsigned char RenderCode[] = { 0x48, 0x8B, 0xC4, 0x48, 0x83, 0xEC, 0x48, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x68, 0x10 };

using RenderFn = void (*)(char* mgr, const void* modelToWorld);
inline RenderFn g_orig;
inline std::atomic<uint64_t> g_calls, g_busyCalls, g_decals, g_lists, g_ticks, g_maxTicks, g_maxDecals;

inline void Hook(char* mgr, const void* modelToWorld)
{
    int decals = *reinterpret_cast<int*>(mgr + OffDecalsToRender);
    int n = *reinterpret_cast<int*>(mgr + OffQueueCount);
    auto queue = *reinterpret_cast<const uint16_t**>(mgr + OffQueue);
    uint64_t lists = 0;
    for (int i = 0; i < n; i++) lists += queue[i] != 0xFFFF;
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    g_orig(mgr, modelToWorld);
    QueryPerformanceCounter(&b);
    uint64_t t = static_cast<uint64_t>(b.QuadPart - a.QuadPart);
    g_calls++;
    if (lists) g_busyCalls++;
    g_decals += static_cast<uint64_t>(decals > 0 ? decals : 0);
    g_lists += lists;
    g_ticks += t;
    for (uint64_t m = g_maxTicks; t > m && !g_maxTicks.compare_exchange_weak(m, t);) {}
    for (uint64_t d = static_cast<uint64_t>(decals > 0 ? decals : 0), m = g_maxDecals; d > m && !g_maxDecals.compare_exchange_weak(m, d);) {}
}

// nullptr when the site is the known build, else why not.
inline const char* CheckSite(const unsigned char* engine)
{
    if (memcmp(engine + RvaRender, RenderCode, sizeof RenderCode)) return "RenderShadows differs from the known build (or is already hooked)";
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

// Trampoline and jump stub in mem (40 bytes, within 2 GB of engine), then the entry jump.
inline bool HookSite(unsigned char* engine, unsigned char* mem, void* hook = reinterpret_cast<void*>(&Hook))
{
    unsigned char* tramp = mem;                       // the 7 moved bytes, then jmp [rip] -> 150857
    memcpy(tramp, RenderCode, 7);
    tramp[7] = 0xFF; tramp[8] = 0x25; memset(tramp + 9, 0, 4);
    void* resume = engine + RvaResume; memcpy(tramp + 13, &resume, 8);
    unsigned char* stub = mem + 24;                   // jmp [rip] -> hook
    stub[0] = 0xFF; stub[1] = 0x25; memset(stub + 2, 0, 4);
    memcpy(stub + 6, &hook, 8);
    FlushInstructionCache(GetCurrentProcess(), mem, 40);
    g_orig = reinterpret_cast<RenderFn>(tramp);
    unsigned char jmp[7] = { 0xE9, 0, 0, 0, 0, 0x90, 0x90 };
    int rel = static_cast<int>(stub - (engine + RvaRender + 5)); memcpy(jmp + 1, &rel, 4);
    return Write(engine + RvaRender, jmp, 7);
}

inline bool Unhook(unsigned char* engine) { return Write(engine + RvaRender, RenderCode, 7); }
}
