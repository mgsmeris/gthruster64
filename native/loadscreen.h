// The window stays alive during map and server loads, and each load is measured.
//
// While the loading screen is up (engine byte 7E22B4) the game thread runs steps of many
// seconds without drawing a frame or looking at its window: Map_LoadModel, the static
// props, all client Lua, and the material system reload the client asks for after it.
// (client 7DE10: UncacheAllMaterials, CacheUsedMaterials.) Windows calls a window that
// was not looked at for 5 seconds "not responding".
//
// Tick() runs between two items of such a step, at most every 200 ms. It draws the loading
// screen once and asks for the next window message without taking it (load_frames: see below). It is called
//   - where the engine logs a load step (its import of tier0 COM_TimestampedLog),
//   - before a Lua file starts (CLuaInterface::FindAndRunScript, vtable slot 97),
//   - before the next material in CMaterialSystem::CacheUsedMaterials (the material's
//     Precache, vtable slot 63, only for the call made at 18D47),
//   - before the next surface of the map while its flags are set (engine 11E810, "RecomputeSurfaceFlags"):
//     that loop loads the map's materials. Its first call on a material is vtable slot 21, which is
//     hooked only while a load runs, and only for the call made at 11E8B2.
// All are pointer swaps in an import table or a vtable; no code is changed.
//
// With our own materialsystem.dll (InstallOwn) the same slots are swapped in its vtables, which have the stock layout; the
// materials' loop point is our material system's own callback (G64MaterialSystem001 SetLoadPoint), as our CacheUsedMaterials
// does not call Precache through the vtable.
//
// With load_frames (g_frames) the same points draw a frame about every 50 to 100 ms instead of every
// 200 ms or later (engine/loadframes.h: the Pacer), the engine's string table repaints come every 50 ms,
// the window's paint, system menu and caption messages are dispatched, and the calls of engine/loadsites.h
// are points as well (TickPoint), so the three loops that ran seconds without one have them.
//
// The browser of the loading page (html_chromium.dll) runs on its own threads and the page's panel
// takes the newest picture when it is painted (menusystem D260), so a repaint is all it needs.
// The engine's own repaints between string table entries (9BFA0) come every 200 ms instead of 80:
// one costs about 30 ms, most of it the browser's picture (0.08 at 3B8748, read only there).
//
// The repaint is the engine's own loading repaint (V_RenderVGuiOnly, 153FB0, which the
// engine itself calls between precached models) without two of its calls: the panel
// Simulate, which would run panel logic in the middle of Lua startup, and the video
// configuration check (1147A0), which can reload every material. Nothing is done while
// the material system is inside a frame. Window messages are not taken from the queue, so no
// key, click or close request is acted on; they wait for the next normal frame as before.
// PeekMessage does deliver messages another thread sent directly (activation, for one);
// there is no form of the call that Windows counts and that does not (measured). The
// engine's window procedure (230D50) only queues events and console text for those, and
// engine/loadcommands.h keeps that text out of the running load.
#pragma once
#include <windows.h>
#include <intrin.h>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "loadbar.h"
#include "engine/loadframes.h"

#pragma comment(lib, "user32.lib")

namespace loadscreen
{
// engine.dll
constexpr size_t RvaLoading = 0x7E22B4, RvaMaterials = 0xDBD180, RvaRender = 0x4D7DF8, RvaToolFramework = 0x4F5F48, RvaVr = 0xD9CD38;
constexpr size_t RvaFrameTime = 0x8ACFB4, RvaGameUi = 0xDA07F0, RvaEngineVGui = 0x249890, RvaRenderVGuiOnly = 0x153FB0, RvaNoSwap = 0x1544AF;
constexpr size_t RvaSurfaceReturn = 0x11E8B8, RvaTableWait = 0x3B8748, RvaTableWaitRead = 0x9BFF0;
constexpr size_t RvaLogSlot = 0x398C30, RvaLevelNameFn = 0x7F370, RvaLevelName = 0x6563C8, RvaSignon = 0x65634C;
// materialsystem.dll
constexpr size_t RvaMsVt = 0xB0960, RvaMaterialVt = 0xADF68, RvaSwap = 0x241D0, RvaBegin = 0x18650, RvaEnd = 0x1ACE0, RvaInFrame = 0x1E310,
                 RvaCacheUsed = 0x18CC0, RvaUncache = 0x249F0, RvaPrecache = 0x10EE0, RvaPrecacheReturn = 0x18D4D, RvaTwoSided = 0xF260;
// lua_shared.dll
constexpr size_t RvaLuaVt = 0x8D8C8, RvaFindAndRun = 0x98F0;

inline const unsigned char RenderVGuiOnlyCode[] = { 0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x0D, 0xC5, 0x91, 0xC6, 0x00, 0xF3, 0x0F, 0x10, 0x0D, 0xF1,
                                                    0x8F, 0x75, 0x00, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0x28, 0x01, 0x00, 0x00 };
inline const unsigned char NoSwapCode[] = { 0x48, 0x8B, 0x0D, 0xCA, 0x8C, 0xC6, 0x00, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0x10, 0x03, 0x00, 0x00, 0x48, 0x8B, 0xD8,
                                            0x48, 0x85, 0xC0, 0x74, 0x08, 0x48, 0x8B, 0x00, 0x48, 0x8B, 0xCB, 0xFF, 0x10, 0x48, 0x8B, 0x03, 0x41, 0xB0, 0x01,
                                            0x45, 0x33, 0xC9, 0x41, 0x0F, 0xB6, 0xD0, 0x48, 0x8B, 0xCB, 0xFF, 0x50, 0x50 };
inline const unsigned char EngineVGuiCode[] = { 0x48, 0x8D, 0x05, 0x09, 0xCB, 0x2A, 0x00, 0xC3 };
inline const unsigned char LevelNameCode[] = { 0x80, 0x3D, 0xE1, 0x25, 0x7A, 0x00, 0x00, 0x74, 0x08, 0x48, 0x8D, 0x05, 0x90, 0x74, 0x32, 0x00, 0xC3,
                                               0x83, 0x3D, 0xC4, 0x6F, 0x5D, 0x00, 0x02, 0x48, 0x8D, 0x05, 0x10, 0xC9, 0x31, 0x00, 0x7C, 0x07,
                                               0x48, 0x8D, 0x05, 0x30, 0x70, 0x5D, 0x00, 0xC3 };
inline const unsigned char InFrameCode[] = { 0x0F, 0xB6, 0x81, 0xF7, 0x2F, 0x00, 0x02, 0xC3 };
inline const unsigned char LoopCallCode[] = { 0xFF, 0x90, 0xF8, 0x01, 0x00, 0x00 };   // call [rax+1F8h] just before 18D4D

inline const unsigned char SurfaceCallCode[] = { 0x48, 0x8B, 0xCF, 0x48, 0x8B, 0x07, 0xFF, 0x90, 0xA8, 0x00, 0x00, 0x00 };   // up to 11E8B8
inline const unsigned char TableWaitCode[] = { 0xF2, 0x0F, 0x10, 0x3D, 0x50, 0xC7, 0x31, 0x00 };                          // movsd xmm7, [3B8748]
inline const unsigned char TwoSidedCode[] = { 0x80, 0x79, 0x33, 0x00, 0x0F, 0x97, 0xC0, 0xC3 };

constexpr double StockTableWait = 0.08, SparseTableWait = 0.2, FrameTableWait = 0.05;

inline unsigned char* g_engine;
inline void* g_loopReturn;
inline void** g_twoSidedSlot;                        // CMaterial vtable slot 21 (HasProxy in our material system)
inline void (*g_setLoadPoint)(void (*point)());      // our material system's load point, null with the stock one
inline bool (*g_mainThread)();
inline void (*g_log)(const char* fmt, ...);
inline void (*g_onMap)(const char* map);             // the map of the running load is known
inline void (*g_onEnd)(bool complete);
inline void (*g_onBegin)();                        // a load begins (loadprof.h)
inline void (*g_onStep)(int id);                     // the step with this number begins
inline void (*g_onStepDone)(const char* name, double ms);   // a step ended after `ms` (engine_load lists the long ones)
inline void (*g_onTick)();                           // between two items of a load step, at most every 200 ms (engine_load runs its game nodes)
inline bool (*g_skipUncache)();                      // engine_load: true when UncacheAllMaterials has nothing to undo
inline bool g_responsive = true;                     // off: measure only
inline bool g_frames;                                // load_frames: a frame about every 50 to 100 ms, the window's messages taken (Install reads it)

struct Step { double ms; int id; char name[112]; };
struct Load
{
    bool active;
    double start, lastStep, lastWindow;
    char step[112];                                  // what runs since lastStep
    char map[64];
    Step longest[5];
    Step gap;                                        // longest time without a window update, and the step it ended in
    int repaints, stockUpdates, luaDepth, luaFiles, models, reloads;
    double luaStart, luaMs, reloadMs, repaintMs, offSince;
    int stepId;
    IO_COUNTERS io;
};
inline void (*g_onSteps)(const Step (&longest)[5]);  // the load is over
inline Load g_load;

inline double NowMs()
{
    static const double perMs = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart / 1000.0; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart / perMs;
}

template <class T> inline T& En(size_t rva) { return *reinterpret_cast<T*>(g_engine + rva); }
template <class F> inline F Virt(void* obj, size_t off) { return reinterpret_cast<F>((*static_cast<void***>(obj))[off / 8]); }
using Plain = void (*)(void*);
inline bool (*g_origTwoSided)(void*);

inline bool Loading() { return g_engine && En<unsigned char>(RvaLoading) != 0; }

inline bool InFrame()
{
    void* mat = En<void*>(RvaMaterials);
    return !mat || Virt<bool (*)(void*)>(mat, 0x398)(mat);
}

// Draws the loading screen once; not inside a frame. False when it cannot be drawn now.
inline bool Repaint()
{
    void* mat = En<void*>(RvaMaterials);
    void* render = En<void*>(RvaRender);
    void* tools = En<void*>(RvaToolFramework);
    if (!mat || !render || !tools || !En<void*>(RvaGameUi)) return false;
    void* vr = En<void*>(RvaVr);
    if (vr && Virt<bool (*)(void*)>(vr, 0xF0)(vr)) return false;
    Virt<void (*)(void*, float)>(mat, 0x128)(mat, En<float>(RvaFrameTime));         // BeginFrame
    Virt<Plain>(render, 0)(render);
    Virt<Plain>(tools, 0x100)(tools);
    void* ctx = Virt<void* (*)(void*)>(mat, 0x310)(mat);
    if (ctx)
    {
        Virt<Plain>(ctx, 0)(ctx);
        Virt<void (*)(void*, bool, bool, bool)>(ctx, 0x50)(ctx, true, true, false); // ClearBuffers
    }
    void* vgui = reinterpret_cast<void* (*)()>(g_engine + RvaEngineVGui)();
    Virt<void (*)(void*, int)>(vgui, 0x68)(vgui, 5);                                // UI panels and cursor
    if (ctx) Virt<Plain>(ctx, 8)(ctx);
    Virt<Plain>(tools, 0x108)(tools);
    Virt<Plain>(render, 8)(render);
    Virt<Plain>(mat, 0x130)(mat);                                                   // EndFrame
    Virt<Plain>(mat, 0x140)(mat);                                                   // SwapBuffers
    return true;
}

inline void LookAtWindow()
{
    MSG m;
    PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE);
}

inline bool CanDraw() { return !InFrame(); }

// The work of a frame before the repaint: the load graph's game nodes, and the bar's value for the dialog.
inline void RunLoadSteps()
{
    if (g_onTick) g_onTick();
    loadbar::Push(NowMs());
}

inline void PumpMessages() { loadframes::PumpWindowMessages(g_frames); }

// The frames of a load. A frame's own window update is noted by HookSwap; anything that reaches a
// point while a frame runs (the messages it dispatches, the engine code it calls) is refused.
inline loadframes::Pacer g_pacer{ { NowMs, CanDraw, RunLoadSteps, Repaint, PumpMessages }, loadframes::SparseConfig };

inline void Keep(Step (&top)[5], double ms, const char* name, int id)
{
    if (ms <= top[4].ms) return;
    int i = 4;
    for (; i > 0 && top[i - 1].ms < ms; i--) top[i] = top[i - 1];
    top[i].ms = ms;
    top[i].id = id;
    strncpy_s(top[i].name, name, _TRUNCATE);
}

inline void EndGap(double now)
{
    Load& l = g_load;
    if (now - l.lastWindow > l.gap.ms) { l.gap.ms = now - l.lastWindow; strncpy_s(l.gap.name, l.step, _TRUNCATE); }
    l.lastWindow = now;
}

inline bool HookTwoSided(void* material);
inline bool Swap(void** at, void* value);

// The surface loop's hook is in place only while a load runs: the slot is also used when drawing.
inline void WatchSurfaces(bool on)
{
    void* stock = reinterpret_cast<void*>(g_origTwoSided), *hook = reinterpret_cast<void*>(&HookTwoSided);
    if (g_twoSidedSlot && *g_twoSidedSlot == (on ? stock : hook)) Swap(g_twoSidedSlot, on ? hook : stock);
}

inline void Begin(double now)
{
    Load& l = g_load;
    l = {};
    l.active = true;
    l.start = l.lastStep = l.lastWindow = now;
    g_pacer.Begin(now);
    strcpy_s(l.step, "load start");
    GetProcessIoCounters(GetCurrentProcess(), &l.io);
    if (g_onStep) g_onStep(0);
    if (g_onBegin) g_onBegin();
    loadbar::Begin(now);
    if (g_responsive) WatchSurfaces(true);
}

inline void Finish(double now, bool complete)
{
    Load& l = g_load;
    if (!l.active) return;
    Keep(l.longest, now - l.lastStep, l.step, l.stepId);
    EndGap(now);
    l.active = false;
    WatchSurfaces(false);
    loadbar::End(complete, now);
    IO_COUNTERS io{};
    GetProcessIoCounters(GetCurrentProcess(), &io);
    if (g_log)
    {
        g_log("load %s: %.1f s%s%s; longest time without a window update %.0f ms (%s); window updates: %d by the engine, %d added (%.0f ms)",
              complete ? "finished" : "ended early", (now - l.start) / 1000, l.map[0] ? ", map " : "", l.map, l.gap.ms, l.gap.name,
              l.stockUpdates, l.repaints, l.repaintMs);
        g_log("load: %d Lua files %.1f s, %d models loaded, %d material reloads %.1f s; file reads %llu, %.0f MB", l.luaFiles, l.luaMs / 1000, l.models,
              l.reloads, l.reloadMs / 1000, static_cast<unsigned long long>(io.ReadOperationCount - l.io.ReadOperationCount),
              (io.ReadTransferCount - l.io.ReadTransferCount) / 1048576.0);
        for (int i = 0; i < 5 && l.longest[i].ms > 0; i++) g_log("load: longest step %d: %.0f ms, %s", i + 1, l.longest[i].ms, l.longest[i].name);
        if (g_frames)
        {
            const loadframes::Stats& f = g_pacer.GetStats();
            g_log("load frames: %u frames, %u due frames the engine could not draw, %u points reached from inside a frame refused, %.0f ms in frames (%.1f%% of the load)",
                  f.frames, f.notDrawn, f.refused, f.frameMs, 100 * f.frameMs / (now - l.start));
        }
    }
    if (g_onSteps) g_onSteps(l.longest);
    if (g_onEnd) g_onEnd(complete);
}

inline void SetMap(const char* name)
{
    Load& l = g_load;
    if (!name || !*name || l.map[0]) return;
    strncpy_s(l.map, name, _TRUNCATE);
    if (g_onMap) g_onMap(l.map);
    loadbar::Map(l.map, NowMs());
}

// Game thread. Follows the engine's loading flag; true while a load runs. The flag drops for
// a moment between the steps of a local game, so a load is over only after 2 s without it.
inline bool Follow(double now)
{
    Load& l = g_load;
    bool on = Loading();
    if (!l.active)
    {
        if (!on) return false;
        Begin(now);
    }
    else if (on) l.offSince = 0;
    else if (!l.offSince) l.offSince = now;
    else if (now - l.offSince > 2000) { Finish(now, false); return false; }
    if (on && !l.map[0] && En<int>(RvaSignon) >= 2) SetMap(reinterpret_cast<const char*>(g_engine + RvaLevelName));
    return on;
}

// Game thread, between two items of a load step.
inline void Tick(double now)
{
    Load& l = g_load;
    if (!g_responsive || now - l.lastWindow < g_pacer.GetConfig().minWaitMs) return;   // the engine drew a moment ago
    const double spent = g_pacer.GetStats().frameMs;
    if (g_pacer.Point()) l.repaints++;               // its SwapBuffers notes the window update
    l.repaintMs += g_pacer.GetStats().frameMs - spent;
}

// A new step starts now.
inline void Mark(const char* name)
{
    if (g_pacer.InFrame()) return;
    double now = NowMs();
    if (!Follow(now)) return;
    Load& l = g_load;
    Keep(l.longest, now - l.lastStep, l.step, l.stepId);
    if (g_onStepDone) g_onStepDone(l.step, now - l.lastStep);
    loadbar::g_bar.Step(name, now);
    if (g_onStep) g_onStep(-1);                      // the repaint
    Tick(now);
    strncpy_s(l.step, name, _TRUNCATE);
    l.lastStep = NowMs();                            // the repaint is not part of either step
    if (g_onStep) g_onStep(++l.stepId);
}

// ---- the swapped pointers ------------------------------------------------------------------
using LogFn = void (*)(const char* fmt, ...);
using SwapFn = void (*)(void*);
using PtrFn = uintptr_t (*)(void*);
using FindFn = uintptr_t (*)(void*, const char*, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
inline LogFn g_origLog;
inline SwapFn g_origSwap;
inline PtrFn g_origPrecache, g_origCacheUsed, g_origUncache;
inline FindFn g_origFind;

// Between Install and Remove. Written by the module's thread, read by the game thread.
inline std::atomic<bool> g_on{false};

inline bool Ours() { return g_engine && (g_load.active || Loading()) && g_mainThread && g_mainThread(); }

// Game thread, from a point inside a long step: a hooked call, or a call site of engine/loadsites.h. A call site stays patched
// when this instance is removed under a running load (a hand-over): it must then do nothing, as the hooks no longer run.
inline void TickPoint()
{
    if (!g_on.load(std::memory_order_acquire) || !Ours()) return;
    double now = NowMs();
    if (Follow(now)) Tick(now);
}

inline void HookLog(const char* fmt, ...)
{
    char text[1024];
    va_list a;
    va_start(a, fmt);
    vsnprintf(text, sizeof text, fmt, a);
    va_end(a);
    g_origLog("%s", text);
    if (!Ours()) return;
    const char* name = text;
    while (*name == ' ') name++;
    if (!strncmp(fmt, "Load of %s", 10)) g_load.models++;
    Mark(name);
    if (g_load.active && !strncmp(name, "SV_SpawnServer(", 15))
    {
        char map[64];
        strncpy_s(map, name + 15, _TRUNCATE);
        if (char* p = strchr(map, ')')) *p = 0;
        SetMap(map);
    }
    if (g_load.active && strstr(name, "Map Load Complete")) Finish(NowMs(), true);
}

inline void HookSwap(void* ms)
{
    g_origSwap(ms);
    if (loadbar::g_wanted && !loadbar::g_tried && g_mainThread && g_mainThread()) loadbar::InstallOnce();
    if (!Ours()) return;
    double now = NowMs();
    Follow(now);
    if (!g_load.active) return;
    EndGap(now);
    if (g_pacer.InFrame()) return;
    loadbar::Push(now);                              // shown by the next frame
    g_load.stockUpdates++;
}

inline uintptr_t HookPrecache(void* material)
{
    if (_ReturnAddress() == g_loopReturn) TickPoint();
    return g_origPrecache(material);
}

inline bool HookTwoSided(void* material)
{
    if (_ReturnAddress() == g_engine + RvaSurfaceReturn) TickPoint();
    return g_origTwoSided(material);
}

inline uintptr_t HookCacheUsed(void* ms)
{
    if (!Ours()) return g_origCacheUsed(ms);
    Mark("materials: load all in use");
    double t = NowMs();
    uintptr_t r = g_origCacheUsed(ms);
    g_load.reloads++;
    g_load.reloadMs += NowMs() - t;
    Mark("after the material load");
    return r;
}

inline uintptr_t HookUncache(void* ms)
{
    if (!Ours()) return g_origUncache(ms);
    if (g_skipUncache && g_skipUncache())
    {
        Mark("materials: unload skipped");
        return 0;
    }
    Mark("materials: unload all");
    return g_origUncache(ms);
}

inline uintptr_t HookFind(void* lua, const char* file, uintptr_t run, uintptr_t errors, uintptr_t type, uintptr_t noReturns)
{
    if (!Ours()) return g_origFind(lua, file, run, errors, type, noReturns);
    char name[112];
    snprintf(name, sizeof name, "Lua file %s", file ? file : "?");
    Mark(name);
    Load& l = g_load;
    l.luaFiles++;
    if (l.luaDepth++ == 0) l.luaStart = NowMs();
    uintptr_t r = g_origFind(lua, file, run, errors, type, noReturns);
    if (l.luaDepth > 0 && --l.luaDepth == 0) l.luaMs += NowMs() - l.luaStart;
    snprintf(name, sizeof name, "after Lua file %s", file ? file : "?");
    Mark(name);
    return r;
}

struct Slot { void** at; void* stock; void* hook; void** orig; };
inline Slot g_slots[6];

// nullptr when every pointer and every function the repaint calls is the known build.
// nullptr when the engine's and lua_shared's pointers and the functions the repaint calls are the known build.
inline const char* CheckEngine(unsigned char* en, unsigned char* lua, void* stockLog)
{
    if (!en || !lua || !stockLog) return "a module is missing";
    if (memcmp(en + RvaRenderVGuiOnly, RenderVGuiOnlyCode, sizeof RenderVGuiOnlyCode) || memcmp(en + RvaNoSwap, NoSwapCode, sizeof NoSwapCode) ||
        memcmp(en + RvaEngineVGui, EngineVGuiCode, sizeof EngineVGuiCode) || memcmp(en + RvaLevelNameFn, LevelNameCode, sizeof LevelNameCode))
        return "engine.dll differs from the known build";
    if (memcmp(en + RvaSurfaceReturn - sizeof SurfaceCallCode, SurfaceCallCode, sizeof SurfaceCallCode) ||
        memcmp(en + RvaTableWaitRead, TableWaitCode, sizeof TableWaitCode) || memcmp(en + RvaTableWait, &StockTableWait, 8))
        return "the engine's loading loops differ from the known build (or are already changed)";
    if (reinterpret_cast<unsigned char**>(lua + RvaLuaVt)[97] != lua + RvaFindAndRun) return "lua_shared.dll differs from the known build (or is already hooked)";
    if (*reinterpret_cast<void**>(en + RvaLogSlot) != stockLog) return "the engine's log import differs from the known build (or is already hooked)";
    return nullptr;
}

// CheckEngine, and the stock materialsystem.dll is the known build.
inline const char* Check(unsigned char* en, unsigned char* ms, unsigned char* lua, void* stockLog)
{
    if (!ms) return "a module is missing";
    if (const char* why = CheckEngine(en, lua, stockLog)) return why;
    if (memcmp(ms + RvaTwoSided, TwoSidedCode, sizeof TwoSidedCode) || reinterpret_cast<unsigned char**>(ms + RvaMaterialVt)[0xA8 / 8] != ms + RvaTwoSided)
        return "the material functions differ from the known build (or are already hooked)";
    if (memcmp(ms + RvaInFrame, InFrameCode, sizeof InFrameCode) || memcmp(ms + RvaPrecacheReturn - sizeof LoopCallCode, LoopCallCode, sizeof LoopCallCode))
        return "materialsystem.dll differs from the known build";
    auto vt = reinterpret_cast<unsigned char**>(ms + RvaMsVt);
    if (vt[0x128 / 8] != ms + RvaBegin || vt[0x130 / 8] != ms + RvaEnd || vt[0x398 / 8] != ms + RvaInFrame) return "the material system's functions differ from the known build";
    if (vt[0x140 / 8] != ms + RvaSwap || vt[0x218 / 8] != ms + RvaCacheUsed || vt[0x208 / 8] != ms + RvaUncache ||
        reinterpret_cast<unsigned char**>(ms + RvaMaterialVt)[0x1F8 / 8] != ms + RvaPrecache)
        return "material system functions differ from the known build (or are already hooked)";
    return nullptr;
}

inline bool Swap(void** at, void* value)
{
    DWORD old;
    if (!VirtualProtect(at, sizeof *at, PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(at, value);
    VirtualProtect(at, sizeof *at, old, &old);
    return true;
}

// Seconds between the engine's repaints while it goes through the string tables; read at each call.
inline bool SetTableWait(double seconds)
{
    long long v;
    memcpy(&v, &seconds, 8);
    void* p;
    memcpy(&p, &v, 8);
    return Swap(reinterpret_cast<void**>(g_engine + RvaTableWait), p);
}

inline void Remove()
{
    loadbar::Remove();
    WatchSurfaces(false);
    if (g_setLoadPoint) g_setLoadPoint(nullptr);
    if (g_engine && En<double>(RvaTableWait) != StockTableWait) SetTableWait(StockTableWait);
    for (Slot& s : g_slots)
        if (s.at && *s.at == s.hook) Swap(s.at, s.stock);
    g_on = false;
}

// Any thread: each pointer changes in one write, and the hooks do nothing outside a load.
inline const char* Install(unsigned char* en, unsigned char* ms, unsigned char* lua, void* stockLog, bool (*mainThread)())
{
    if (const char* why = Check(en, ms, lua, stockLog)) return why;
    auto vt = reinterpret_cast<void**>(ms + RvaMsVt);
    const Slot slots[6] = {
        { reinterpret_cast<void**>(en + RvaLogSlot), stockLog, reinterpret_cast<void*>(&HookLog), reinterpret_cast<void**>(&g_origLog) },
        { vt + 0x140 / 8, ms + RvaSwap, reinterpret_cast<void*>(&HookSwap), reinterpret_cast<void**>(&g_origSwap) },
        { vt + 0x218 / 8, ms + RvaCacheUsed, reinterpret_cast<void*>(&HookCacheUsed), reinterpret_cast<void**>(&g_origCacheUsed) },
        { vt + 0x208 / 8, ms + RvaUncache, reinterpret_cast<void*>(&HookUncache), reinterpret_cast<void**>(&g_origUncache) },
        { reinterpret_cast<void**>(ms + RvaMaterialVt) + 0x1F8 / 8, ms + RvaPrecache, reinterpret_cast<void*>(&HookPrecache), reinterpret_cast<void**>(&g_origPrecache) },
        { reinterpret_cast<void**>(lua + RvaLuaVt) + 97, lua + RvaFindAndRun, reinterpret_cast<void*>(&HookFind), reinterpret_cast<void**>(&g_origFind) },
    };
    g_engine = en;
    g_loopReturn = ms + RvaPrecacheReturn;
    g_mainThread = mainThread;
    g_origTwoSided = reinterpret_cast<bool (*)(void*)>(ms + RvaTwoSided);
    g_twoSidedSlot = reinterpret_cast<void**>(ms + RvaMaterialVt) + 0xA8 / 8;
    loadbar::g_engine = en;
    loadbar::g_mainThread = mainThread;
    loadbar::g_now = NowMs;
    for (int i = 0; i < 6; i++) { g_slots[i] = slots[i]; *slots[i].orig = slots[i].stock; }
    for (const Slot& s : slots)
        if (!Swap(s.at, s.hook)) { Remove(); return "could not write a pointer"; }
    g_pacer.Reconfigure(g_frames ? loadframes::FrameConfig : loadframes::SparseConfig);
    if (g_responsive) SetTableWait(g_frames ? FrameTableWait : SparseTableWait);
    g_on = true;
    return nullptr;
}
// With our own materialsystem.dll: `materials` is its IMaterialSystem, `materialVtable` the vtable of its material class and
// `setLoadPoint` its G64MaterialSystem001 SetLoadPoint. Its vtables have the stock layout, so the same slots are swapped; the
// pointers they held are the originals. Precache is not hooked: our CacheUsedMaterials reaches the load point itself.
inline const char* InstallOwn(unsigned char* en, void* materials, void** materialVtable, unsigned char* lua, void* stockLog,
                              bool (*mainThread)(), void (*setLoadPoint)(void (*point)()))
{
    if (!materials || !materialVtable || !setLoadPoint) return "our material system did not answer";
    if (const char* why = CheckEngine(en, lua, stockLog)) return why;
    auto vt = *static_cast<void***>(materials);
    void** swapSlot = vt + 0x140 / 8;
    void** cacheUsedSlot = vt + 0x218 / 8;
    void** uncacheSlot = vt + 0x208 / 8;
    void** surfaceSlot = materialVtable + 0xA8 / 8;
    if (*swapSlot == reinterpret_cast<void*>(&HookSwap) || *cacheUsedSlot == reinterpret_cast<void*>(&HookCacheUsed) ||
        *uncacheSlot == reinterpret_cast<void*>(&HookUncache) || *surfaceSlot == reinterpret_cast<void*>(&HookTwoSided))
        return "our material system is already hooked";
    const Slot slots[6] = {
        { reinterpret_cast<void**>(en + RvaLogSlot), stockLog, reinterpret_cast<void*>(&HookLog), reinterpret_cast<void**>(&g_origLog) },
        { swapSlot, *swapSlot, reinterpret_cast<void*>(&HookSwap), reinterpret_cast<void**>(&g_origSwap) },
        { cacheUsedSlot, *cacheUsedSlot, reinterpret_cast<void*>(&HookCacheUsed), reinterpret_cast<void**>(&g_origCacheUsed) },
        { uncacheSlot, *uncacheSlot, reinterpret_cast<void*>(&HookUncache), reinterpret_cast<void**>(&g_origUncache) },
        { reinterpret_cast<void**>(lua + RvaLuaVt) + 97, lua + RvaFindAndRun, reinterpret_cast<void*>(&HookFind), reinterpret_cast<void**>(&g_origFind) },
        {},
    };
    g_engine = en;
    g_loopReturn = nullptr;
    g_mainThread = mainThread;
    g_origTwoSided = reinterpret_cast<bool (*)(void*)>(*surfaceSlot);
    g_twoSidedSlot = surfaceSlot;
    loadbar::g_engine = en;
    loadbar::g_mainThread = mainThread;
    loadbar::g_now = NowMs;
    for (int i = 0; i < 6; i++) { g_slots[i] = slots[i]; if (slots[i].orig) *slots[i].orig = slots[i].stock; }
    for (const Slot& s : slots)
        if (s.at && !Swap(s.at, s.hook)) { Remove(); return "could not write a pointer"; }
    g_setLoadPoint = setLoadPoint;
    setLoadPoint(&TickPoint);
    g_pacer.Reconfigure(g_frames ? loadframes::FrameConfig : loadframes::SparseConfig);
    if (g_responsive) SetTableWait(g_frames ? FrameTableWait : SparseTableWait);
    g_on = true;
    return nullptr;
}
}
