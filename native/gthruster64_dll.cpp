// gthruster64-ingame.dll - in-process half of gthruster64, loaded into gmod_win64.exe.
//
// 1. Finds the client Lua state through lua_shared's ILuaShared interface.
// 2. Runs its work on the game thread from a detour at lua_pcall's entry (never through
//    Lua debug hooks, never from another thread).
// 3. While gthruster64 is recording, runs LuaJIT's built-in sampling profiler and emits
//    every sample (VM state + Lua stack) as an ETW event, so it lands in the same trace
//    as the CPU samples and frames and the analyzer can merge them by time.
// 4. gThruster64's optimizations, all native: userdata relink, GC pause, LuaJIT limits
//    (NativeSetup), call-site timing, engine profiler reports. It never runs, adds or
//    changes Lua code: servers see the Lua environment exactly as without it.

#include <windows.h>
#include <tlhelp32.h>
#include <TraceLoggingProvider.h>
#include <array>
#include <atomic>
#include <memory>
#include <cstdio>
#include <cstdarg>
#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include <utility>
#include <intrin.h>
#include <cstdint>
#include "core/g64core.h"
#include "bigalloc.h"
#include "loadscreen.h"
#include "matsys/g64_material_ext.h"
#include "gameui_video.h"
#include "session/generated_frames.h"
#include "engine/load.h"
#include "engine/errorlog.h"
#include "engine/loadcommands.h"
#include "engine/loadsites.h"
#include "engine/luafiles.h"
#include "readahead.h"
#include "packcache.h"
#include "imgresize.h"
#include "pictures.h"
#include "panelorder.h"
#include "spawnicons.h"
#include "steamprogress.h"
#include "lookupcache.h"
#include "fs/lookup_cache.h"
#include "texstream.h"
#include "meshstage.h"
#include "qms.h"
#include "jobpool.h"
#include "bones.h"
#include "ikguard.h"
#include "farview.h"
#include "fullbatches.h"
#include "propdraw.h"
#include "translucency.h"
#include "voxelbits.h"
#include "shadowstat.h"
#include "dispshadow.h"
#include "modelrefresh.h"
#include "fontcache.h"
#include "glyphlookup.h"
#include "textdraw.h"
#include "lightcache.h"
#include "propambient.h"
#include "proprelight.h"
#include "lightstyles.h"
#include "physsqrt.h"
#include "engine/longframe.h"
#include "engine/packets.h"
#include "engine/savedreferences.h"
#include "engine/sqlfiles.h"
#include "engine/deltamerge.h"
#include "engine/packetreader.h"
#include "engine/baselinecopy.h"
#include "engine/interptime.h"
#include "engine/nearestplayer.h"
#include "engine/posenames.h"
#include "engine/predictioncopy.h"
#include "engine/sequencerate.h"
#include "engine/thinkwalk.h"
#include "engine/varhistory.h"
#include "engine/lightmarks.h"
#include "engine/lightblocks.h"
#include "engine/lightmapteam.h"
#include "engine/depthfill.h"
#include "engine/treewalks.h"
#include "engine/leafsystem.h"
#include "engine/shadowcut.h"
#include "engine/weaponfields.h"
#include "matcache.h"
#include "memstat.h"
#include "entsgetall.h"
#include "entsfind.h"
#include "traceresult.h"
#include "luac_calls.h"
#include "telemetry.h"
#include "sa12/enginestate.h"
#include "profiler.h"
#include "loadprof.h"
#include "jitstat.h"
#include "vprofrec.h"
#include "logrotate.h"
#include "sa12/sa12_hook.h"
#include "render/render_link.h"
#include "redirect.h"

// {6F1B7C2E-9A4D-4E3B-8C51-2D7E9F0A4B13}
TRACELOGGING_DEFINE_PROVIDER(g_tl, "GThruster64-InGame",
    (0x6f1b7c2e, 0x9a4d, 0x4e3b, 0x8c, 0x51, 0x2d, 0x7e, 0x9f, 0x0a, 0x4b, 0x13));

struct lua_State;
struct lua_Debug;
typedef void (*lua_Hook)(lua_State*, lua_Debug*);
typedef void (*luaJIT_profile_callback)(void* data, lua_State* L, int samples, int vmstate);

static int (*p_lua_sethook)(lua_State*, lua_Hook, int, int);
static lua_Hook (*p_lua_gethook)(lua_State*);
static int (*p_lua_gethookmask)(lua_State*);
static int (*p_lua_gethookcount)(lua_State*);
static int (*p_luaL_loadbuffer)(lua_State*, const char*, size_t, const char*);
static int (*p_lua_pcall)(lua_State*, int, int, int);
static const char* (*p_lua_tolstring)(lua_State*, int, size_t*);
static void (*p_lua_settop)(lua_State*, int);
static int (*p_lua_gettop)(lua_State*);
static void (*p_profile_start)(lua_State*, const char*, luaJIT_profile_callback, void*);
static void (*p_profile_stop)(lua_State*);
static const char* (*p_profile_dumpstack)(lua_State*, const char*, int, size_t*);
static void* (*p_CreateInterface)(const char*, int*);
static void (*p_pushcclosure)(lua_State*, int (*)(lua_State*), int);
static void (*p_setfield)(lua_State*, int, const char*);
static int (*p_lua_toboolean)(lua_State*, int);
static int (*p_lua_gc)(lua_State*, int, int);
static void (*p_getfield)(lua_State*, int, const char*);
static void (*p_pushstring)(lua_State*, const char*);
static void (*p_rawget)(lua_State*, int);
static int (*p_lua_type)(lua_State*, int);
static int (*(*p_tocfunction)(lua_State*, int))(lua_State*);
constexpr int LUA_REGISTRYINDEX = -10000;
constexpr int LUA_GLOBALSINDEX = -10002;

static HMODULE g_self;
static wchar_t g_dir[MAX_PATH];

// The VM swap (newvm.cpp, luavm.h; option lua_vm=1 with "gthruster64 launch"). Under the
// new VM the parts that read the stock VM's internal structures stay off: the userdata
// relink, GC call-site timing and the JIT monitor (they work by offsets into beta3).
extern "C" bool NewVmArm(void (*report)(bool ok, const char* why), char* why, size_t n);
extern "C" bool NewVmOn();
extern "C" bool NewVmElsewhere(HMODULE lua);
extern "C" void NewVmPcallHook(bool on);
extern "C" int NewVmHookFlags(lua_State* L);
extern "C" const char* NewVmVersion();
extern "C" lua_State* NewVmMainThread(lua_State* L);   // the main thread of the state a thread or coroutine belongs to
#include "newvm.h"
static bool g_newVm;
static std::atomic<lua_State*> g_L{nullptr};      // current client state
static std::atomic<unsigned> g_stateChanges{0};   // raised by Main before it stores another g_L
static std::atomic<void*> g_iface{nullptr};
static std::atomic<int> g_tasks{0};                // bit flags, run on the game thread
enum { TaskInit = 1, TaskProfOn = 2, TaskProfOff = 4, TaskUnpatch = 8, TaskTest = 32, TaskVprof = 64 };
static bool g_profiling;
static lua_State* g_profL;
static std::atomic<long long> g_samples{0};

// The shared core (core/g64core.h, gthruster64_core.dll next to this module): one log written by its
// own thread, the job scheduler and the frame profiler. Loaded right after this module starts, on a
// thread of its own (never under the loader lock); until then the log writes each line itself.
static std::atomic<const G64Core*> g_core{nullptr};

// One line per call. With the core: queued and written by the core's writer thread, so the caller
// never waits for the disk (about 2 us instead of 180). Without it: appended here, with append-only
// access, which Windows serves at the end of file in one step, so lines from several threads or
// processes (the game, the tests' child processes) never overwrite each other.
static void Log(const char* fmt, ...)
{
    if (const G64Core* c = g_core.load(std::memory_order_acquire))
    {
        va_list ap; va_start(ap, fmt); c->LogV(fmt, ap); va_end(ap);
        return;
    }
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%sgthruster64-dll.log", g_dir);
    char line[2048];
    SYSTEMTIME t; GetLocalTime(&t);
    int n = snprintf(line, sizeof line, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap; va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof line - size_t(n) - 1, fmt, ap);
    va_end(ap);
    size_t len = size_t(n) + (m < 0 ? 0 : (std::min)(size_t(m), sizeof line - size_t(n) - 2));
    line[len++] = '\n';
    HANDLE f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD put = 0;
    WriteFile(f, line, DWORD(len), &put, nullptr);
    CloseHandle(f);
}

template <class T> static bool Get(HMODULE m, const char* name, T& out)
{
    out = reinterpret_cast<T>(GetProcAddress(m, name));
    if (!out) Log("missing export %s", name);
    return out != nullptr;
}

static bool Resolve(HMODULE lua)
{
    static bool done = false;
    if (done) return true;
    done = Get(lua, "lua_sethook", p_lua_sethook) & Get(lua, "lua_gethook", p_lua_gethook) &
           Get(lua, "lua_gethookmask", p_lua_gethookmask) & Get(lua, "lua_gethookcount", p_lua_gethookcount) &
           Get(lua, "luaL_loadbuffer", p_luaL_loadbuffer) & Get(lua, "lua_pcall", p_lua_pcall) &
           Get(lua, "lua_tolstring", p_lua_tolstring) & Get(lua, "lua_settop", p_lua_settop) &
           Get(lua, "lua_gettop", p_lua_gettop) & Get(lua, "luaJIT_profile_start", p_profile_start) &
           Get(lua, "luaJIT_profile_stop", p_profile_stop) &
           Get(lua, "luaJIT_profile_dumpstack", p_profile_dumpstack) &
           Get(lua, "CreateInterface", p_CreateInterface) &
           Get(lua, "lua_pushcclosure", p_pushcclosure) & Get(lua, "lua_setfield", p_setfield) &
           Get(lua, "lua_toboolean", p_lua_toboolean) & Get(lua, "lua_gc", p_lua_gc) &
           Get(lua, "lua_getfield", p_getfield) & Get(lua, "lua_pushstring", p_pushstring) &
           Get(lua, "lua_rawget", p_rawget) & Get(lua, "lua_type", p_lua_type) &
           Get(lua, "lua_tocfunction", p_tocfunction);
    return done;
}

// ---- GC phase timing ----------------------------------------------------------------
// gthruster64 writes gthruster64-gc-sites.txt: call sites in lua_shared that reach LuaJIT's
// atomic GC phase (and its sub-phases) and lj_str_resize. Each call's rel32 is pointed at
// a stub near lua_shared ("push site; jmp ThunkEntry", thunk.asm). The thunk is fully
// transparent: this LuaJIT build relies on volatile registers surviving calls to its own
// functions, which an ABI-following C++ wrapper breaks (that crashed the game once).

constexpr int MaxSites = 96;
struct GcSite
{
    unsigned char* at = nullptr;   // the patched call instruction, or vtable slot
    int32_t origRel = 0;
    bool slot = false;             // at is an 8-byte function pointer (virtual call), not E8 rel32
    void* origPtr = nullptr;
    char label[40] = {};
    std::atomic<uint64_t> count{0}, ticks{0}, maxTicks{0};
    uint64_t lastCount = 0, lastTicks = 0;
};
static GcSite g_sites[MaxSites];
static int g_nSites;
static double g_tscMs;                       // TSC ticks per ms
static std::atomic<bool> g_gcPatched{false};
constexpr double GcEventMs = 0.25;           // calls longer than this become trace events

// shared with thunk.asm
extern "C" DWORD g_thunkTid = 0;
extern "C" uint64_t g_thunkTargets[MaxSites] = {};
extern "C" uint64_t g_shadowSp = 0;
extern "C" uint64_t g_shadow[64 * 3] = {};
extern "C" void ThunkEntry();

// ---- userdata relink ---------------------------------------------------------------
// LuaJIT keeps every userdata on its own list behind the main thread, and the atomic GC
// phase walks that whole list looking for finalizers (lj_gc_separateudata, ~85 ns per
// object). GMod creates hundreds of thousands of Vector/Angle userdata between cycles,
// which makes atomic take 30-57 ms. A userdata whose metatable has no __gc never needs
// that check: moving it onto the ordinary root list keeps it collected by the sweep but
// takes it out of atomic's walk.
//
// GCudata (GC64): +0 nextgc, +8 marked (0x08 finalized), +9 gct (12 = udata),
// +10 udtype (0 = plain), +32 metatable. GCtab +0x0A nomm: bit 0x04 set = no __gc
// (LuaJIT's negative metamethod cache, only set after a lookup found none).
// global_State: +0x31 gc state, +0x38 root, +0x70 estimate, +0xC8 mainthread.

constexpr int MaxTypes = 32;
struct UdType { const void* mt; char name[24]; bool relink; };
static UdType g_types[MaxTypes];
static int g_nTypes;
static bool g_relinkOn;
static int g_histLeft = 2;                  // userdata histograms still to log
// The udata list as the relink pass sees it: new objects arrive right after the main
// thread, then a scanned segment of objects that stay (g_front .. *g_scanPrev), then
// objects not looked at yet. Nothing is freed while the GC is in pause/propagate, so
// these pointers stay valid until gc.estimate changes (a cycle finished).
static char* g_relinkG;
static uint64_t g_relinkEstimate;
static char* g_front;                       // first kept object of the scanned segment
static char** g_scanPrev;                   // link to continue scanning from; null = done
static uint64_t g_relinked, g_relinkPasses, g_relinkTicks, g_relinkMaxTicks, g_relinkMovedLast;
constexpr int RelinkBudget = 20000;         // objects looked at per pass

static void RelinkReset() { g_relinkG = nullptr; }

static const char* TypeName(const void* mt)
{
    for (int i = 0; i < g_nTypes; i++) if (g_types[i].mt == mt) return g_types[i].name;
    return nullptr;
}

static bool Relinkable(char* o)
{
    if (static_cast<uint8_t>(o[9]) != 12 || o[10] != 0 || (o[8] & 0x08)) return false;
    auto mt = *reinterpret_cast<char**>(o + 32);
    if (!mt) return false;
    for (int i = 0; i < g_nTypes; i++)
        if (g_types[i].mt == mt) return g_types[i].relink && (mt[0x0A] & 0x04);
    return false;
}

// Game thread only (inside our hook or a Lua call), so the GC is not running.
static void RelinkPass(char* g)
{
    if (!g_relinkOn || !g || *reinterpret_cast<uint8_t*>(g + 0x31) > 1) return;   // sweep keeps a cursor into root
    auto mainth = *reinterpret_cast<char**>(g + 0xC8);
    if (!mainth) return;
    uint64_t est = *reinterpret_cast<uint64_t*>(g + 0x70);
    if (g != g_relinkG || est != g_relinkEstimate)
    {
        g_relinkG = g; g_relinkEstimate = est;
        g_front = nullptr; g_scanPrev = reinterpret_cast<char**>(mainth);
    }
    uint64_t t0 = __rdtsc();
    auto root = reinterpret_cast<char**>(g + 0x38);
    int budget = RelinkBudget;
    uint64_t moved = 0;
    __try
    {
        // 1. objects created since the last pass, in front of the scanned segment
        if (g_front)
        {
            auto prev = reinterpret_cast<char**>(mainth);
            char* o = *prev;
            for (; o && o != g_front && budget > 0; budget--)
            {
                char* next = *reinterpret_cast<char**>(o);
                if (Relinkable(o)) { *prev = next; *reinterpret_cast<char**>(o) = *root; *root = o; moved++; }
                else prev = reinterpret_cast<char**>(o);
                o = next;
            }
            if (o == g_front) g_front = *reinterpret_cast<char**>(mainth);   // first object kept (or the old front)
        }
        // 2. continue through objects not looked at yet
        if (g_scanPrev && budget > 0)
        {
            auto prev = g_scanPrev;
            char* o = *prev;
            for (; o && budget > 0; budget--)
            {
                char* next = *reinterpret_cast<char**>(o);
                if (Relinkable(o)) { *prev = next; *reinterpret_cast<char**>(o) = *root; *root = o; moved++; }
                else { if (!g_front) g_front = o; prev = reinterpret_cast<char**>(o); }
                o = next;
            }
            // segment empty: keep scanning from the head (new objects land there)
            g_scanPrev = o ? prev : (g_front ? nullptr : reinterpret_cast<char**>(mainth));
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { g_relinkOn = false; Log("relink: fault, turned off"); return; }
    uint64_t t = __rdtsc() - t0;
    g_relinked += moved; g_relinkMovedLast += moved; g_relinkPasses++; g_relinkTicks += t;
    if (t > g_relinkMaxTicks) g_relinkMaxTicks = t;
}

static void LogRelinkSummary(lua_State* L)
{
    if (g_newVm)   // game thread: the VM moves userdata in lua_setmetatable (lj_gmod.c)
    {
        if (!L) return;
        NvGc st;
        NewVmGcState(L, &st, false);
        static uint64_t lastMoved, lastBack;
        if (st.udmoved < lastMoved || st.udback < lastBack) lastMoved = lastBack = 0;   // another Lua state than last time
        Log("relink (in the VM): %llu userdata kept off the finalizer walk (%llu total), %llu put on it after their metatable got a __gc",
            st.udmoved - lastMoved, st.udmoved, st.udback - lastBack);
        lastMoved = st.udmoved; lastBack = st.udback;
        return;
    }
    if (!g_relinkPasses) return;
    double tsc = g_tscMs ? g_tscMs : 1e6;
    Log("relink: %llu passes, %llu userdata moved (%llu total), %.1f ms total, max %.2f ms",
        g_relinkPasses, g_relinkMovedLast, g_relinked, g_relinkTicks / tsc, g_relinkMaxTicks / tsc);
    g_relinkPasses = 0; g_relinkMovedLast = 0; g_relinkTicks = 0; g_relinkMaxTicks = 0;
}

// Userdata list by metatable: shows which types fill atomic's walk.
struct HistE { const void* mt; uint64_t n; };
static HistE g_hist[256];
static int g_histN;
static uint64_t g_histTotal, g_histOther;
static void HistAdd(void*, const void* mt)
{
    g_histTotal++;
    int i = 0;
    while (i < g_histN && g_hist[i].mt != mt) i++;
    if (i < g_histN) g_hist[i].n++;
    else if (g_histN < 256) g_hist[g_histN++] = { mt, 1 };
    else g_histOther++;
}
static void HistPrint(bool (*noGc)(const void* mt))
{
    Log("userdata list after atomic: %llu objects, %d metatables", g_histTotal, g_histN);
    for (int k = 0; k < 10 && k < g_histN; k++)
    {
        int best = k;
        for (int i = k + 1; i < g_histN; i++) if (g_hist[i].n > g_hist[best].n) best = i;
        std::swap(g_hist[k], g_hist[best]);
        const char* name = TypeName(g_hist[k].mt);
        auto mt = g_hist[k].mt;
        Log("  %8llu  %-16s mt %p%s", g_hist[k].n, name ? name : "?", mt, noGc(mt) ? "  (no __gc)" : "");
    }
    if (g_histOther) Log("  %8llu  (more metatables)", g_histOther);
    g_histN = 0; g_histTotal = g_histOther = 0;
}
static void LogUdataHistogram(char* g)
{
    auto mainth = *reinterpret_cast<char**>(g + 0xC8);
    for (auto o = mainth ? *reinterpret_cast<char**>(mainth) : nullptr; o && g_histTotal < 20000000; o = *reinterpret_cast<char**>(o))
        HistAdd(nullptr, static_cast<uint8_t>(o[9]) == 12 ? *reinterpret_cast<void**>(o + 32) : reinterpret_cast<void*>(1));
    HistPrint([](const void* mt) { auto t = static_cast<const char*>(mt); return t && t != reinterpret_cast<const char*>(1) && (t[0x0A] & 0x04) != 0; });
}
// The same under the new VM, from the VM's own walk (game thread, inside its GC).
static lua_State* g_histL;
static void LogUdataHistogramVm(lua_State* L)
{
    NewVmUdataWalk(L, HistAdd, nullptr);
    g_histL = L;
    HistPrint([](const void* mt) { return mt && !NewVmMtHasGc(g_histL, mt); });
}

// After each atomic phase: the collector's weak-table list (g->gc.weak, linked through
// GCtab.gclist) is still intact. Its size explains time spent in the inlined gc_clearweak.
// GCtab (GC64): +0x08 marked, +0x10 array, +0x18 gclist, +0x30 asize, +0x34 hmask.
static uint64_t g_subTicksThisAtomic;
static void LogWeakTables(char* g, double atomicMs, double subMs)
{
    __try
    {
        uint64_t n = 0, slots = 0, big1 = 0, big2 = 0, big3 = 0, kWeak = 0, vWeak = 0;
        for (auto t = *reinterpret_cast<char**>(g + 0x58); t && n < 200000; t = *reinterpret_cast<char**>(t + 0x18))
        {
            uint64_t sz = *reinterpret_cast<uint32_t*>(t + 0x30) + uint64_t(*reinterpret_cast<uint32_t*>(t + 0x34)) + 1;
            uint8_t marked = *reinterpret_cast<uint8_t*>(t + 0x08);
            if (marked & 0x08) kWeak++;
            if (marked & 0x10) vWeak++;
            n++; slots += sz;
            if (sz > big1) { big3 = big2; big2 = big1; big1 = sz; } else if (sz > big2) { big3 = big2; big2 = sz; } else if (sz > big3) big3 = sz;
        }
        if (g_histLeft > 0) { g_histLeft--; LogUdataHistogram(g); }   // the walk costs a few ms
        Log("atomic %.1f ms (%.1f ms outside timed sub-steps): %llu weak tables (%llu weak keys, %llu weak values), %llu slots, largest %llu / %llu / %llu",
            atomicMs, atomicMs - subMs, n, kWeak, vWeak, slots, big1, big2, big3);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { Log("atomic %.1f ms: weak list walk faulted", atomicMs); }
}

// The same under the new VM: called from the end of its atomic phase.
static void LogWeakTablesVm(lua_State* L, double atomicMs, double subMs)
{
    NvGc st;
    NewVmGcState(L, &st, true);
    if (g_histLeft > 0) { g_histLeft--; LogUdataHistogramVm(L); }
    Log("atomic %.1f ms (%.1f ms outside timed sub-steps): %llu weak tables, %llu slots, largest %llu / %llu / %llu",
        atomicMs, atomicMs - subMs, st.weak, st.weakslots, st.weakbig[0], st.weakbig[1], st.weakbig[2]);
}

static lua_State* g_timerL;   // the state whose GC phase is being reported (new VM)

extern "C" void GcRecordTsc(uint64_t i, uint64_t t)
{
    if (i >= MaxSites) return;
    auto& s = g_sites[i];
    if (strncmp(s.label, "atomic.", 7) == 0) g_subTicksThisAtomic += t;
    else if (strcmp(s.label, "atomic") == 0 && g_newVm)
    {
        if (g_timerL && t / g_tscMs >= 2.0) LogWeakTablesVm(g_timerL, t / g_tscMs, g_subTicksThisAtomic / g_tscMs);
        g_subTicksThisAtomic = 0;
    }
    else if (strcmp(s.label, "atomic") == 0)
    {
        auto L = reinterpret_cast<char*>(g_L.load());
        auto g = L ? *reinterpret_cast<char**>(L + 0x10) : nullptr;
        if (g && t / g_tscMs >= 2.0) LogWeakTables(g, t / g_tscMs, g_subTicksThisAtomic / g_tscMs);
        g_subTicksThisAtomic = 0;
    }
    s.count++; s.ticks += t;
    uint64_t m = s.maxTicks.load();
    while (t > m && !s.maxTicks.compare_exchange_weak(m, t)) {}
    double ms = t / g_tscMs;
    if (ms >= GcEventMs)
    {
        UINT64 heap = 0; UINT32 strs = 0;
        if (g_newVm)
        {
            NvGc st{};
            if (g_timerL) { NewVmGcState(g_timerL, &st, false); heap = st.total; strs = st.strnum; }
        }
        else
        {
            auto L = reinterpret_cast<char*>(g_L.load());
            auto g = L ? *reinterpret_cast<char**>(L + 0x10) : nullptr;   // G(L)
            heap = g ? *reinterpret_cast<UINT64*>(g + 0x20) : 0;   // gc.total
            strs = g ? *reinterpret_cast<UINT32*>(g + 0x0C) : 0;   // strnum
        }
        TraceLoggingWrite(g_tl, "GcPhase", TraceLoggingOpcode(13),
            TraceLoggingFloat32(static_cast<float>(ms), "ms"),
            TraceLoggingUInt64(heap, "heap"),
            TraceLoggingUInt32(strs, "strings"),
            TraceLoggingString(s.label, "phase"));
    }
}

static bool OptionOn(const char* key);
static bool g_gcPacing;   // gc_pacing: the new VM's collector works in small steps (lua-stability-plan, step 2)
static double CalibrateTsc()
{
    LARGE_INTEGER f, q0, q1; QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q0); uint64_t t0 = __rdtsc();
    Sleep(50);
    QueryPerformanceCounter(&q1); uint64_t t1 = __rdtsc();
    double ms = (q1.QuadPart - q0.QuadPart) * 1000.0 / f.QuadPart;
    return (t1 - t0) / ms;
}
static unsigned char* AllocNear(unsigned char* base, size_t size)
{
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t a = (reinterpret_cast<uintptr_t>(base) & ~(gran - 1)) - gran;
         a > reinterpret_cast<uintptr_t>(base) - 0x70000000ull; a -= gran)
        if (auto p = VirtualAlloc(reinterpret_cast<void*>(a), size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE))
            return static_cast<unsigned char*>(p);
    return nullptr;
}

// New VM: its GC phases arrive here (game thread, inside the GC) and count as sites.
static int g_vmSite0 = -1;   // first of the phase sites
// Lua collector time per frame (new VM: its step and full-collection timers), for the 30 s
// summary and the telemetry frame. Game thread only.
struct GcFrames { uint64_t frames; double ms, worst; uint64_t over1, over2, over5; };
static GcFrames g_gcFrames;
static double g_frameGcMs;
static void OnVmGcPhase(lua_State* L, int phase, uint64_t ticks)
{
    g_timerL = L;
    GcRecordTsc(g_vmSite0 + phase, ticks);
    g_timerL = nullptr;
}

// A collector step of the new VM took GcLongStepMs or more, against a limit of 0.25 ms: whose time was it? A step whose own time is
// short was interrupted by Windows; the rest is one piece of work that was not split. At most GcLongStepLines in 30 s.
constexpr double GcLongStepMs = 2.0;
constexpr int GcLongStepLines = 10;
static std::atomic<int> g_gcLongSteps;     // since the last summary; a server on its own thread steps its state there
static void OnVmLongStep(lua_State*, const NvLongStep* s)
{
    if (++g_gcLongSteps > GcLongStepLines) return;
    static const char* const states[] = { "pause", "propagate", "atomic", "sweep strings", "sweep", "finalize" };
    const double ms = s->ticks / g_tscMs, own = (std::min)(s->cpu / g_tscMs, ms);
    Log("long collector step: %.2f ms, the thread ran %.2f ms of it and was held up for %.2f ms; %s to %s, heap %.1f MB, %.0f KB freed, %.2f ms in %llu returns of memory to Windows",
        ms, own, ms - own, states[s->from], states[s->to], s->heap / 1048576.0, s->freed / 1024.0, s->sysfreeticks / g_tscMs, static_cast<unsigned long long>(s->sysfrees));
}

// Runs on the game thread (inside our Lua hook), so no GC code is executing while the
// call instructions change.
static void PatchGcSites()
{
    if (g_gcPatched) return;
    if (g_newVm && g_vmSite0 < 0 && g_nSites + NvPhases <= MaxSites)
    {
        // the new VM times its own phases (lj_gc.c): no call sites in lua_shared to patch
        if (g_tscMs == 0) g_tscMs = CalibrateTsc();
        static const char* const labels[NvPhases] = { "atomic", "atomic.remark", "atomic.roots", "atomic.grayagain",
            "atomic.separate udata", "atomic.mark finalizers", "atomic.clear weak", "string table resize",
            "step", "full collection", "step.propagate", "step.sweep strings", "step.sweep", "step.finalize" };
        g_vmSite0 = g_nSites;
        for (auto l : labels) strncpy_s(g_sites[g_nSites++].label, l, _TRUNCATE);
        NewVmGcLongStep(OnVmLongStep, static_cast<uint64_t>(GcLongStepMs * g_tscMs));
        NewVmGcTimer(OnVmGcPhase);
        Log("GC timing: inside the new VM (%d phases)", NvPhases);
        // paced with time bounds per step and per frame; HitchCheck tells it when a frame begins
        g_gcPacing = OptionOn("gc_pacing");
        NewVmGcPace(g_gcPacing, g_tscMs);
        Log("GC pacing: %s", g_gcPacing ? "on" : "off (gc_pacing=0)");
    }
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%sgthruster64-gc-sites.txt", g_dir);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"r") != 0 || !f) { Log("GC timing: no site list"); return; }
    // stubs must sit within 2 GB of the module whose call is patched: one page per module
    struct Mod { char name[32]; unsigned char* base; unsigned char* stubs; int used; };
    Mod mods[8] = {}; int nMods = 0;
    auto modFor = [&](const char* name) -> Mod* {
        for (int m = 0; m < nMods; m++) if (strcmp(mods[m].name, name) == 0) return &mods[m];
        if (nMods == 8) return nullptr;
        char file[48]; sprintf_s(file, "%s.dll", name);
        auto b = reinterpret_cast<unsigned char*>(GetModuleHandleA(file));
        if (!b) return nullptr;
        unsigned char* st = AllocNear(b, 4096);
        if (!st) { Log("site timing: no memory near %s", file); return nullptr; }
        Mod& m = mods[nMods++];
        strcpy_s(m.name, name); m.base = b; m.stubs = st; m.used = 0;
        return &m;
    };
    if (g_tscMs == 0) g_tscMs = CalibrateTsc();
    g_thunkTid = GetCurrentThreadId();   // the game thread: we run inside its Lua hook

    char line[256]; int patched = 0, skipped = 0;
    while (fgets(line, sizeof line, f) && g_nSites < MaxSites)
    {
        if (line[0] == '#') continue;
        // "site target label" (lua_shared) or "module:site target label"
        char modName[32] = "lua_shared";
        const char* rest = line;
        const char* colon = strchr(line, ':');
        const char* space = strchr(line, ' ');
        if (colon && space && colon < space && colon - line < 31)
        {
            memcpy(modName, line, colon - line); modName[colon - line] = 0;
            rest = colon + 1;
        }
        // "vt:" = a vtable slot holding the target's address (times every virtual call)
        bool slot = strncmp(rest, "vt:", 3) == 0;
        if (slot) rest += 3;
        // "obj:" = a global in the module holding an interface pointer, then a vtable slot index:
        // times every call through that slot (e.g. all traces through IEngineTrace)
        bool obj = strncmp(rest, "obj:", 4) == 0;
        if (obj) { rest += 4; slot = true; }
        if (g_newVm && !strcmp(modName, "lua_shared")) continue;   // the stock VM's code, not running
        unsigned site = 0, target = 0; char label[64] = {};
        if (sscanf_s(rest, "%x %x %63[^\r\n]", &site, &target, label, static_cast<unsigned>(sizeof label)) < 3) continue;
        Mod* mod = modFor(modName);
        if (!mod || mod->used >= 4096 / 32) { skipped++; continue; }
        unsigned char* base = mod->base;
        unsigned char* at = base + site;
        if (obj)
        {
            // target = slot index; the slot's current value becomes the target
            unsigned char* object = *reinterpret_cast<unsigned char**>(at);
            unsigned char** vtable = object ? *reinterpret_cast<unsigned char***>(object) : nullptr;
            if (!vtable || target > 64) { skipped++; continue; }
            at = reinterpret_cast<unsigned char*>(vtable + target);
            unsigned char* fn = *reinterpret_cast<unsigned char**>(at);
            bool ours = false;
            for (int m = 0; m < nMods; m++) ours |= fn >= mods[m].stubs && fn < mods[m].stubs + 4096;
            MEMORY_BASIC_INFORMATION mbi{};
            if (ours || !VirtualQuery(fn, &mbi, sizeof mbi) || !(mbi.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE)))
            { skipped++; continue; }
            base = fn; target = 0;   // the slot check below then compares the slot with itself
        }
        int32_t rel = 0;
        if (slot) { if (*reinterpret_cast<unsigned char**>(at) != base + target) { skipped++; continue; } }
        else
        {
            rel = *reinterpret_cast<int32_t*>(at + 1);
            if (at[0] != 0xE8 || at + 5 + rel != base + target) { skipped++; continue; } // not the call we expect
        }

        int i = g_nSites++;
        g_thunkTargets[i] = reinterpret_cast<uint64_t>(base + target);
        g_sites[i].at = at; g_sites[i].origRel = rel; g_sites[i].slot = slot;
        g_sites[i].origPtr = slot ? *reinterpret_cast<void**>(at) : nullptr;
        strncpy_s(g_sites[i].label, label, _TRUNCATE);
        unsigned char* stub = mod->stubs + 32 * mod->used++;   // push imm32 i ; jmp qword [rip+0] ; dq ThunkEntry
        stub[0] = 0x68; *reinterpret_cast<int32_t*>(stub + 1) = i;
        stub[5] = 0xFF; stub[6] = 0x25; *reinterpret_cast<int32_t*>(stub + 7) = 0;
        *reinterpret_cast<void**>(stub + 11) = reinterpret_cast<void*>(&ThunkEntry);

        DWORD old;
        if (slot)
        {
            VirtualProtect(at, 8, PAGE_READWRITE, &old);
            InterlockedExchangePointer(reinterpret_cast<void**>(at), stub);
            VirtualProtect(at, 8, old, &old);
        }
        else
        {
            VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &old);
            *reinterpret_cast<int32_t*>(at + 1) = static_cast<int32_t>(stub - (at + 5));
            VirtualProtect(at, 5, old, &old);
            FlushInstructionCache(GetCurrentProcess(), at, 5);
        }
        patched++;
    }
    fclose(f);
    g_gcPatched = true;
    Log("GC timing: %d call sites patched, %d skipped (bytes did not match)", patched, skipped);
}

// Puts the original calls back (game thread), so a newer module can patch them itself.
static void UnpatchGcSites()
{
    for (int i = 0; i < g_nSites; i++)
    {
        auto at = g_sites[i].at;
        if (!at) continue;
        DWORD old;
        if (g_sites[i].slot)
        {
            VirtualProtect(at, 8, PAGE_READWRITE, &old);
            InterlockedExchangePointer(reinterpret_cast<void**>(at), g_sites[i].origPtr);
            VirtualProtect(at, 8, old, &old);
        }
        else
        {
            VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &old);
            *reinterpret_cast<int32_t*>(at + 1) = g_sites[i].origRel;
            VirtualProtect(at, 5, old, &old);
            FlushInstructionCache(GetCurrentProcess(), at, 5);
        }
        g_sites[i].at = nullptr;
    }
    if (g_vmSite0 >= 0) { NewVmGcTimer(nullptr); g_vmSite0 = -1; }
    Log("GC timing: %d call sites restored", g_nSites);
}
static std::atomic<bool> g_unpatched{false};

// Every 30 s. Under the new VM only from the game thread (reads the VM through its API).
// state: the Lua state to report on (default: the client state).
#include "gcworker.h"
static bool g_gcWorkerOn;   // gc_worker: the collector also works while the frame limiter sleeps (gcworker.h)
static bool g_engineFrameOn;   // engine_frame: our own CEngine::Frame (engine/frame.h, docs/engine-frame.md)
static void InstallGcWorkerOnce()   // game thread, between frames; after InstallEngineFrameOnce
{
    static bool tried;
    // engine_frame runs the collector as a job itself; when it could not be installed the sleep hook stands in
    if (tried || !OptionOn("gc_worker") || g_engineFrameOn) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    HMODULE t0 = GetModuleHandleW(L"tier0.dll");
    void* sleep = t0 ? reinterpret_cast<void*>(GetProcAddress(t0, "ThreadSleep")) : nullptr;
    const char* why = !g_newVm ? "needs lua_vm=1" : !g_gcPacing ? "needs gc_pacing=1" : !en ? "engine.dll not loaded" : gcworker::CheckSite(en, sleep);
    if (!why && !gcworker::Start({ NewVmGcOffGet, NewVmGcOffReady, NewVmGcOffStep }, g_tscMs)) why = "no worker thread";
    if (!why && !gcworker::Hook(en, sleep)) { gcworker::Stop(); why = "could not write the import slot"; }
    g_gcWorkerOn = !why;
    if (why) Log("GC worker: not installed (%s)", why);
    else Log("GC worker: marks and sweeps while the frame limiter sleeps");
}
static void RemoveGcWorker()   // game thread
{
    if (!g_gcWorkerOn || !gcworker::Unhook()) return;
    g_gcWorkerOn = false;
    NewVmGcOffSet(nullptr);
    gcworker::Stop();
}
static bool g_gcJobOn;       // engine_frame: the collector's turns run as scheduler jobs in the limiter's wait
static void LogGcWorker(const NvGc& st)
{
    using namespace gcworker;
    if (!g_gcWorkerOn && !g_gcJobOn) return;
    Log("GC worker: %llu sleeps used (%llu ended before it began), %.1f ms of work, %.0f%% of all collector work so far; game thread waited for it %.3f ms in total, worst %.3f ms",
        static_cast<unsigned long long>(g_offers), static_cast<unsigned long long>(g_missed), g_workTicks / g_ticksPerMs,
        st.work ? 100.0 * st.offwork / st.work : 0.0, g_waitTotal / g_ticksPerMs, g_waitWorst / g_ticksPerMs);
    g_offers = g_missed = g_steps = g_workTicks = g_waitWorst = g_waitTotal = 0;
}

#include "engine/frame.h"
static bool g_engineFrameTried;           // InstallEngineFrameOnce has run with the switch on
static const char* g_engineFrameWhyNot;   // why it did not go in then; null before that and when it is installed
static void InstallEngineFrameOnce()   // game thread, between frames; after PatchGcSites
{
    if (g_engineFrameTried || !OptionOn("engine_frame")) return;
    g_engineFrameTried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    const G64Core* core = g_core.load(std::memory_order_acquire);
    const bool collector = OptionOn("gc_worker") && g_newVm && g_gcPacing;
    engineframe::IdleWork idle{};
    if (collector) idle = { gcworker::Offer, gcworker::RunTurn, gcworker::TakeBack };
    const char* why = !core ? "the shared core is not loaded" : engineframe::CheckSites(en);
    if (collector && !why) gcworker::StartAsJob({ NewVmGcOffGet, NewVmGcOffReady, NewVmGcOffStep }, g_tscMs);
    if (!why) why = engineframe::Install(en, core, idle);
    g_engineFrameWhyNot = why;
    g_engineFrameOn = !why;
    g_gcJobOn = collector && g_engineFrameOn;
    if (collector && !g_gcJobOn) gcworker::Stop();
    if (why) Log("engine frame: not installed (%s)", why);
    else Log("engine frame: our own CEngine::Frame%s", g_gcJobOn ? ", the collector works in the limiter's wait" : "");
}
static void RemoveEngineFrame()   // game thread
{
    if (!g_engineFrameOn) return;
    engineframe::Remove();
    g_engineFrameOn = false;
    if (g_gcJobOn) { NewVmGcOffSet(nullptr); gcworker::Stop(); g_gcJobOn = false; }
}
static void LogEngineFrame()
{
    if (!g_engineFrameOn) return;
    const engineframe::Stats st = engineframe::ReadStats();
    Log("engine frame: %llu frames, %llu limiter waits (%llu offered to the collector), game thread held back by the render thread %llu times, %llu frames left to the engine (file system diagnostic on)",
        static_cast<unsigned long long>(st.frames), static_cast<unsigned long long>(st.limiterWaits),
        static_cast<unsigned long long>(st.idleOffers), static_cast<unsigned long long>(st.renderStalls),
        static_cast<unsigned long long>(st.engineFrames));
    if (const G64Core* core = g_core.load(std::memory_order_acquire))
    {
        G64TeamStats team{};
        core->TeamRead(&team);
        Log("frame helpers: %d (%d asleep, %s), %llu loops, %llu with a helper, %llu wakes", team.helpers, team.asleep,
            team.haltingWait ? "halting wait" : "spinning wait", static_cast<unsigned long long>(team.loops),
            static_cast<unsigned long long>(team.helped), static_cast<unsigned long long>(team.wakes));
    }
}
// A game DLL as the game loaded it, or null when it is not loaded or is our replacement (gthruster64\bin\win64, mod_* switches):
// the fixes that patch a stock DLL at its known offsets leave our own DLLs alone, whose layout is not the stock one.
static unsigned char* StockModule(const wchar_t* name)
{
    HMODULE module = GetModuleHandleW(name);
    if (!module) return nullptr;
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    if (!length || length >= MAX_PATH || !_wcsnicmp(path, g_dir, wcslen(g_dir))) return nullptr;
    return reinterpret_cast<unsigned char*>(module);
}
// Why StockModule gave null: our own DLL stands in the stock one's place, or the game has not loaded one. A fix written for the
// stock DLL is left out in both cases, but only the second is a fault.
static const char* WhyNoStock(const wchar_t* name, const char* ours, const char* absent)
{
    return GetModuleHandleW(name) ? ours : absent;
}


#include "engine/renderwait.h"
static bool g_renderWaitOn;   // render_wait_idle, render_queue_idle, async_server_idle: the game thread's waits for a pool job run the idle work (engine/renderwait.h)
static void InstallRenderWaitOnce()   // game thread, between frames; after InstallEngineFrameOnce
{
    static bool tried;
    if (tried || !g_engineFrameOn) return;
    const unsigned sites = (OptionOn("render_wait_idle") ? renderwait::EndFrame : 0u) | (OptionOn("render_queue_idle") ? renderwait::QueueFlush : 0u)
                         | (OptionOn("async_server_idle") ? renderwait::AsyncServer : 0u);
    if (!sites) return;
    tried = true;
    auto vstdlib = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"vstdlib.dll"));
    auto matsys = StockModule(L"materialsystem.dll");
    auto poolVar = vstdlib ? reinterpret_cast<void**>(GetProcAddress(reinterpret_cast<HMODULE>(vstdlib), "g_pThreadPool")) : nullptr;
    void* pool = poolVar ? *poolVar : nullptr;
    auto engine = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    const char* why = renderwait::Install(vstdlib, matsys, engine, pool, GetCurrentThreadId(), sites);
    g_renderWaitOn = !why;
    if (why) Log("render wait: not installed (%s)", why);
    else Log("render wait: the collector works while the game thread waits for a pool job (render thread at the end of the frame %s, full render queue %s, async server %s)",
             sites & renderwait::EndFrame ? "on" : "off", sites & renderwait::QueueFlush ? "on" : "off", sites & renderwait::AsyncServer ? "on" : "off");
}
static void RemoveRenderWait()   // game thread, before RemoveEngineFrame
{
    if (!g_renderWaitOn) return;
    renderwait::Remove();
    g_renderWaitOn = false;
}
static void LogRenderWait()
{
    if (!g_renderWaitOn) return;
    const renderwait::Stats st = renderwait::ReadStats();
    Log("render wait: %llu waits for a pool job, %llu offered to the idle work (end of frame %llu/%llu, full render queue %llu/%llu, async server %llu/%llu)",
        static_cast<unsigned long long>(st.waits), static_cast<unsigned long long>(st.offers),
        static_cast<unsigned long long>(st.offersAt[0]), static_cast<unsigned long long>(st.waitsAt[0]),
        static_cast<unsigned long long>(st.offersAt[1]), static_cast<unsigned long long>(st.waitsAt[1]),
        static_cast<unsigned long long>(st.offersAt[2]), static_cast<unsigned long long>(st.waitsAt[2]));
}

#include "engine/passjobs.h"
#include "engine/boxcorners.h"
static unsigned char* g_passJobsAt;   // client base while installed
// How many threads a bone pass may use: more than the game's four frame locks only when no thread asks for one, and when the box
// corners the IK traces read are no longer shared.
static int ThreadsForBonePasses()
{
    if (!OptionOn("bone_pass_threads")) return passjobs::FrameLockThreads;
    auto engine = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    const char* why = StockModule(L"datacache.dll") ? "the game's datacache.dll has four frame locks" : !engine ? "engine.dll not loaded" : boxcorners::Install(engine);
    if (!why) return passjobs::BonePassThreads;
    Log("pass jobs: bone passes keep to %d threads (%s)", passjobs::FrameLockThreads, why);
    return passjobs::FrameLockThreads;
}
static void InstallPassJobsOnce()   // game thread, between frames: no pass is running
{
    static bool tried;
    if (tried || !OptionOn("pass_jobs")) return;
    auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    if (!cl) return;   // client.dll comes with the first map: try again then
    tried = true;
    const G64Core* core = g_core.load(std::memory_order_acquire);
    const int threads = ThreadsForBonePasses();
    const char* why = passjobs::Install(cl, core, threads);
    if (why) { boxcorners::Remove(); Log("pass jobs: not installed (%s)", why); return; }
    g_passJobsAt = cl;
    Log("pass jobs: the client's bone passes run as jobs of the shared scheduler, on %d threads at most", threads);
}
static void RemovePassJobs()   // game thread, between frames
{
    if (!g_passJobsAt) return;
    passjobs::Remove(passjobs::Bones);
    if (const char* why = boxcorners::Remove()) Log("pass jobs: the box corners' function was not restored (%s)", why);
    g_passJobsAt = nullptr;
}
static void LogPassJobs()
{
    if (!g_passJobsAt) return;
    const passjobs::Stats st = passjobs::ReadStats(passjobs::Bones);
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    if (st.passes) Log("pass jobs: %llu passes, %llu items, %llu jobs submitted, %.1f us per pass",
                       static_cast<unsigned long long>(st.passes), static_cast<unsigned long long>(st.items), static_cast<unsigned long long>(st.jobs),
                       static_cast<double>(st.ticks) * 1e6 / static_cast<double>(frequency.QuadPart) / static_cast<double>(st.passes));
}

// The particle simulation and the server's query cache, as jobs too: the engine makes a kernel event per helper of each pass.
static bool g_particleJobsOn, g_queryJobsOn;
static void InstallParticleJobsOnce()   // game thread, between frames: neither pass is running
{
    static bool triedClient, triedServer;
    if ((triedClient && triedServer) || !OptionOn("particle_jobs")) return;
    const G64Core* core = g_core.load(std::memory_order_acquire);
    if (auto cl = triedClient ? nullptr : reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll")))
    {
        triedClient = true;
        const char* why = passjobs::InstallParticles(cl, core);
        g_particleJobsOn = !why;
        Log(why ? "particle jobs: not installed (%s)" : "particle jobs: the particle simulation runs as jobs of the shared scheduler", why);
    }
    if (auto sv = triedServer ? nullptr : reinterpret_cast<unsigned char*>(GetModuleHandleW(L"server.dll")))
    {
        triedServer = true;
        const char* why = passjobs::InstallQueries(sv, core);
        g_queryJobsOn = !why;
        Log(why ? "query jobs: not installed (%s)" : "query jobs: the server's query cache is updated by jobs of the shared scheduler", why);
    }
}
static void RemoveParticleJobs()   // game thread, between frames
{
    if (g_particleJobsOn) passjobs::Remove(passjobs::Particles);
    if (g_queryJobsOn) passjobs::Remove(passjobs::Queries);
    g_particleJobsOn = g_queryJobsOn = false;
}
static void LogParticleJobs()
{
    const struct { const char* name; bool on; passjobs::PassKind kind; } passes[] = { { "particle", g_particleJobsOn, passjobs::Particles }, { "query", g_queryJobsOn, passjobs::Queries } };
    for (const auto& pass : passes)
    {
        const passjobs::Stats st = pass.on ? passjobs::ReadStats(pass.kind) : passjobs::Stats{};
        if (st.passes) Log("%s jobs: %llu passes, %llu items, %llu jobs submitted", pass.name, static_cast<unsigned long long>(st.passes),
                           static_cast<unsigned long long>(st.items), static_cast<unsigned long long>(st.jobs));
    }
}

static void LogGcSummary(bool gameThread = false, lua_State* state = nullptr)
{
    if (g_newVm != gameThread) return;
    if (!state) state = g_L.load();
    LogRelinkSummary(state);
    if (!g_nSites || g_tscMs == 0) return;
    auto L = reinterpret_cast<char*>(state);
    auto g = L && !g_newVm ? *reinterpret_cast<char**>(L + 0x10) : nullptr;
    if (L && g_newVm)
    {
        NvGc st;
        NewVmGcState(reinterpret_cast<lua_State*>(L), &st, false);
        Log("GC heap %.0f MB, %u strings, pause %d, stepmul %d", st.total / 1048576.0, st.strnum, st.pause, st.stepmul);
        g_gcLongSteps = 0;
        GcFrames& w = g_gcFrames;
        if (w.frames)
            Log("GC per frame: %llu frames, %.3f ms average, worst %.2f ms; frames with >= 1 ms: %llu, >= 2 ms: %llu, >= 5 ms: %llu",
                static_cast<unsigned long long>(w.frames), w.ms / w.frames, w.worst, static_cast<unsigned long long>(w.over1),
                static_cast<unsigned long long>(w.over2), static_cast<unsigned long long>(w.over5));
        w = {};
        if (g_gcPacing)
            Log("GC pacing: %u collections so far, %u steps put off to a later frame, %.2f work units per byte now%s",
                st.cycles, st.held, st.rate / 256.0, st.rate ? "" : " (not paced: first collection, or a script set its own pause)");
        LogGcWorker(st);
        LogEngineFrame();
    }
    if (g)
        Log("GC heap %.0f MB, %u strings, pause %d, stepmul %d",
            *reinterpret_cast<UINT64*>(g + 0x20) / 1048576.0, *reinterpret_cast<UINT32*>(g + 0x0C),
            *reinterpret_cast<int*>(g + 0x7C), *reinterpret_cast<int*>(g + 0x78));
    for (int i = 0; i < g_nSites; i++)
    {
        auto& s = g_sites[i];
        uint64_t n = s.count.load(), t = s.ticks.load();
        if (n == s.lastCount) continue;
        Log("  %-28s %6llu calls  %8.1f ms total  max %6.2f ms", s.label,
            static_cast<unsigned long long>(n - s.lastCount), (t - s.lastTicks) / g_tscMs, s.maxTicks.exchange(0) / g_tscMs);
        s.lastCount = n; s.lastTicks = t;
    }
}

static lua_State* g_testL;
// Test hook for native\selftest.cpp: patch the GC sites for a Lua state the caller owns,
// on the calling thread, outside the game.
extern "C" __declspec(dllexport) int GThruster64SelfTest(lua_State* L, int unpatch)
{
    if (unpatch) { UnpatchGcSites(); g_gcPatched = false; g_nSites = 0; g_testL = nullptr; return 0; }
    g_newVm = NewVmOn();   // the test may come before Main has looked
    g_L = L;
    g_testL = L;   // Main may reset g_L (it finds no client state outside the game)
    PatchGcSites();
    return g_nSites;
}
extern "C" __declspec(dllexport) void GThruster64SelfTestReport() { LogGcSummary(g_newVm, g_testL); }
// Returns once every line logged so far is in the file (tests read the log while the module runs).
extern "C" __declspec(dllexport) void GThruster64FlushLog()
{
    if (const G64Core* c = g_core.load(std::memory_order_acquire)) c->LogFlush();
}

// ---- game-thread work -------------------------------------------------------------

static void ProfileCallback(void*, lua_State* L, int samples, int vmstate)
{
    size_t len = 0;
    // 'p' full path, 'l' line, ';' separator; negative depth = root first
    const char* s = p_profile_dumpstack(L, "pl;", -48, &len);
    if (!s) len = 0;
    if (len > 4000) len = 4000;
    g_samples += samples;
    TraceLoggingWrite(g_tl, "Sample", TraceLoggingOpcode(10),
        TraceLoggingUInt8(static_cast<UINT8>(vmstate), "vm"),
        TraceLoggingInt32(samples, "n"),
        TraceLoggingCountedString(s ? s : "", static_cast<USHORT>(len), "stack"));
}

static std::atomic<ULONGLONG> g_retryAt{0};   // native setup to run again (GMod not fully loaded)

// gthruster64_log(...) (selftest only) writes its arguments to gthruster64-dll.log
static int LuaLog(lua_State* L)
{
    std::string line;
    for (int i = 1, n = p_lua_gettop(L); i <= n; i++)
    {
        size_t len = 0; const char* s = p_lua_tolstring(L, i, &len);
        if (i > 1) line += "\t";
        line.append(s ? s : "(non-string)", s ? len : 12);
    }
    Log("lua: %s", line.c_str());
    return 0;
}

// GMod's lua_topointer returns obfuscated addresses, so read the argument's TValue
// directly: lua_State +0x20 base; GC64 TValue = itype << 47 | GCobj*, table itype 0x1FFF4.
static const void* TableArg(lua_State* L, int idx)
{
    if (p_lua_gettop(L) < idx) return nullptr;
    auto base = *reinterpret_cast<uint64_t**>(reinterpret_cast<char*>(L) + 0x20);
    uint64_t v = base[idx - 1];
    if ((v >> 47) != 0x1FFF4) return nullptr;
    return reinterpret_cast<const void*>(v & ((1ull << 47) - 1));
}

// Names a userdata type in the histogram; relink = true lets the relink pass move its
// objects (still only while LuaJIT has cached that the metatable has no __gc).
static void RegisterType(const char* name, const void* mt, bool relink)
{
    int i = 0;
    while (i < g_nTypes && g_types[i].mt != mt) i++;
    if (i == g_nTypes) { if (g_nTypes == MaxTypes) return; g_nTypes++; }
    g_types[i].mt = mt; g_types[i].relink = relink;
    strncpy_s(g_types[i].name, name, _TRUNCATE);
    RelinkReset();
    Log("gc type %s mt %p%s", name, mt, relink ? " (relink)" : "");
}

static void SetRelink(bool on)
{
    if (g_newVm)   // the VM does it itself, for every type without a __gc
    {
        g_histLeft = 1;
        Log(on ? "relink: inside the new VM (lua_setmetatable)" : "relink: off in the new VM (gc_udata_move=0)");
        return;
    }
    g_relinkOn = on;
    RelinkReset();
    g_histLeft = 1;
    Log("relink %s", on ? "on" : "off");
}

// ---- Native setup (gThruster64) ------------------------------------------------------
// Everything gThruster64 changes in the client Lua state, done through LuaJIT's C API on
// the game thread. No Lua code runs and nothing is added to the Lua environment: the
// module only reads the registry (where GMod keeps its metatables) and calls LuaJIT's own
// C functions. Servers see the same globals, hooks and functions as without it.

// registry[name] as a table pointer (stack left as it was); null if it isn't a table
static const void* RegistryTable(lua_State* L, const char* name)
{
    int top = p_lua_gettop(L);
    p_getfield(L, LUA_REGISTRYINDEX, name);   // the registry has no metatable: no metamethods run
    const void* t = TableArg(L, top + 1);
    p_lua_settop(L, top);
    return t;
}

// rawget(registry[name], key) ~= nil, without metamethods
static bool RegistryRawHas(lua_State* L, const char* name, const char* key)
{
    int top = p_lua_gettop(L);
    p_getfield(L, LUA_REGISTRYINDEX, name);
    bool has = false;
    if (TableArg(L, top + 1))
    {
        p_pushstring(L, key);
        p_rawget(L, top + 1);
        has = p_lua_type(L, -1) != 0;   // LUA_TNIL
    }
    p_lua_settop(L, top);
    return has;
}

static bool InModule(const void* p, const wchar_t* module)
{
    auto base = reinterpret_cast<const unsigned char*>(GetModuleHandleW(module));
    if (!base || !p) return false;
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    return p >= base && p < base + nt->OptionalHeader.SizeOfImage;
}

static bool InSelf(const void* p)
{
    HMODULE m = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              static_cast<LPCWSTR>(p), &m) && m == g_self;
}

// LuaJIT's limits: the defaults (1000 traces, 512 KB machine code) are small for a big
// gamemode, and once full LuaJIT throws away ALL compiled code. Calls LuaJIT's own
// jit.opt.start C function directly with the arguments; if anything has replaced it with
// a Lua function, it is left alone (that would run Lua code).
static bool SetJitLimits(lua_State* L)
{
    int top = p_lua_gettop(L);
    bool ok = false;
    p_getfield(L, LUA_REGISTRYINDEX, "_LOADED");
    if (TableArg(L, top + 1))
    {
        p_pushstring(L, "jit.opt");
        p_rawget(L, top + 1);
        if (TableArg(L, top + 2))
        {
            p_pushstring(L, "start");
            p_rawget(L, top + 2);
            auto fn = p_tocfunction(L, top + 3);
            if (fn && (g_newVm ? InSelf(reinterpret_cast<const void*>(fn)) : InModule(reinterpret_cast<const void*>(fn), L"lua_shared.dll")))
            {
                p_pushstring(L, "maxtrace=20000");
                p_pushstring(L, "maxrecord=20000");
                p_pushstring(L, "maxmcode=65536");
                if (p_lua_pcall(L, 3, 0, 0) == 0) ok = true;
                else { const char* e = p_lua_tolstring(L, -1, nullptr); Log("jit limits: %s", e ? e : "error"); }
            }
            else Log("jit limits: jit.opt.start is not LuaJIT's own function, left alone");
        }
    }
    p_lua_settop(L, top);
    return ok;
}

// Userdata types: the relink moves Vector/Angle/VMatrix (only while they have no __gc);
// the other names only label the userdata histogram in gthruster64-dll.log.
static const char* const g_relinkNames[] = { "Vector", "Angle", "VMatrix" };
static const char* const g_labelNames[] = { "Entity", "Player", "Weapon", "Vehicle", "NPC", "NextBot", "CSEnt",
    "PhysObj", "IMaterial", "ITexture", "IMesh", "CEffectData", "CTakeDamageInfo", "CLuaEmitter", "CLuaParticle",
    "CNewParticleEffect", "CSoundPatch", "ConVar", "CUserCmd", "CMoveData", "Panel", "ProjectedTexture",
    "pixelvis_handle_t", "bf_read", "IGModAudioChannel", "File", "SurfaceInfo", "CLuaLocomotion" };

// Returns false while GMod hasn't created its metatables yet (run again later).
// Options gc_udata_move=1 (the relink; under the new VM the VM's own move) and jit_limits=1 (the collector's pause and
// LuaJIT's limits). In safe mode nothing of the state is read.
static lua_State* g_setupFor;
static int g_setupRetries;   // tries that came before GMod's metatables, for the state being set up
static bool g_jitRaised;
static bool SafeMode();
static bool NativeSetup(lua_State* L)
{
    if (SafeMode() || g_setupFor == L) return true;
    if (!RegistryTable(L, "Vector")) return false;   // GMod's types not registered yet
    g_setupFor = L;
    g_nTypes = 0;
    for (auto name : g_relinkNames)
        if (auto mt = RegistryTable(L, name))
        {
            bool gc = RegistryRawHas(L, name, "__gc");
            RegisterType(name, mt, !gc);
            if (gc) Log("%s has __gc: not relinked", name);
        }
    for (auto name : g_labelNames)
        if (auto mt = RegistryTable(L, name)) RegisterType(name, mt, false);
    const bool move = OptionOn("gc_udata_move");
    SetRelink(move);
    const char* relink = !move ? "off" : g_newVm ? "in the VM" : "on";
    if (!OptionOn("jit_limits"))
    {
        g_jitRaised = false;
        Log("native setup: %d types, relink %s, gc pause and jit limits left as they are (jit_limits=0)", g_nTypes, relink);
        return true;
    }
    int oldPause = p_lua_gc(L, 6, 200);   // LUA_GCSETPAUSE: next cycle when the heap doubles
    bool jit = g_jitRaised = SetJitLimits(L);
    Log("native setup: %d types, relink %s, gc pause %d -> 200, jit limits %s", g_nTypes, relink, oldPause, jit ? "raised" : "unchanged");
    return true;
}

// gthruster64_native_setup() (selftest only): NativeSetup on the test's state; returns its result.
static int LuaNativeSetup(lua_State* L)
{
    g_setupFor = nullptr;
    p_lua_settop(L, 0);
    p_pushstring(L, !NativeSetup(L) ? "not ready" : g_jitRaised ? "ok" : "ok, jit unchanged");
    return 1;
}

// gthruster64_gc_pass(): one relink pass now (tests).
static int LuaGcPass(lua_State* L)
{
    RelinkPass(*reinterpret_cast<char**>(reinterpret_cast<char*>(L) + 0x10));
    return 0;
}

// Test hooks for native\selftest.cpp: gthruster64_* functions in a state the caller owns.
// Never registered in the game.
extern "C" __declspec(dllexport) int GThruster64Register(lua_State* L)
{
    if (!Resolve(GetModuleHandleW(L"lua_shared.dll"))) return 0;
    g_newVm = NewVmOn();
    p_pushcclosure(L, LuaLog, 0);         p_setfield(L, LUA_GLOBALSINDEX, "gthruster64_log");
    p_pushcclosure(L, LuaNativeSetup, 0); p_setfield(L, LUA_GLOBALSINDEX, "gthruster64_native_setup");
    p_pushcclosure(L, LuaGcPass, 0);      p_setfield(L, LUA_GLOBALSINDEX, "gthruster64_gc_pass");
    return 1;
}
extern "C" __declspec(dllexport) unsigned long long GThruster64Relinked() { LogRelinkSummary(g_L.load()); return g_relinked; }

// Scheduling (gThruster64): Windows may run the game at reduced clocks under power
// throttling (EcoQoS); opt the process out. The game thread stays at normal priority:
// tier0's CThreadFastMutex::Lock (rva B9A6) asks for the thread's priority once its spin
// phase is spent and, when it is above normal, waits with Sleep(1) instead of Sleep(0),
// so a raised game thread stalls a whole millisecond on any long-held engine lock.
// Runs on the game thread.
static void TuneScheduling()
{
    static bool done = false;
    if (done) return;
    done = true;
    PROCESS_POWER_THROTTLING_STATE pt = {};
    pt.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    pt.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    pt.StateMask = 0;   // controlled and off
    BOOL a = SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof pt);
    Log("scheduling: power throttling off %s, game thread priority %d", a ? "ok" : "failed", GetThreadPriority(GetCurrentThread()));
}

// The game thread and the render thread pass the frame between them every frame (command buffers, the queue, the
// constants), so they run best on cores that share a last-level cache and, on hybrid CPUs, on the performance cores.
// Windows places threads without knowing that pair. Once the render thread's id is known both get CPU sets (a preference
// the scheduler keeps; every other thread, the workers included, stays free):
//  - CPUs with more than one efficiency class (Intel hybrid): the cores of the highest class;
//  - CPUs with more than one L3 cache (AMD Zen 2 CCXs, several CCDs): the cores of the L3 the game thread is on now;
//  - otherwise nothing is set.
// MMCSS ("Games") is not used: its boost lifts a thread above every other thread of the game, which on CPUs with few cores
// can starve the render and worker threads, and no measurement showed a gain.
static std::vector<ULONG> CriticalCpuSets(const char*& why)
{
    std::vector<ULONG> out;
    ULONG size = 0;
    GetSystemCpuSetInformation(nullptr, 0, &size, GetCurrentProcess(), 0);
    std::vector<unsigned char> buffer(size);
    if (!size || !GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()), size, &size, GetCurrentProcess(), 0))
    { why = "no CPU set information"; return out; }
    struct Set { ULONG id; BYTE group, index, efficiency; };
    std::vector<Set> sets;
    BYTE lowest = 255, highest = 0;
    for (ULONG at = 0; at < size;)
    {
        auto* info = reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data() + at);
        if (!info->Size) break;
        if (info->Type == CpuSetInformation)
        {
            const auto& c = info->CpuSet;
            sets.push_back({ c.Id, BYTE(c.Group), c.LogicalProcessorIndex, c.EfficiencyClass });
            lowest = (std::min)(lowest, c.EfficiencyClass); highest = (std::max)(highest, c.EfficiencyClass);
        }
        at += info->Size;
    }
    if (sets.empty()) { why = "no CPU sets"; return out; }
    if (highest != lowest)
    {
        for (const Set& s : sets) if (s.efficiency == highest) out.push_back(s.id);
        why = "performance cores";
        return out;
    }
    // L3 caches and the processors each serves
    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationCache, nullptr, &bytes);
    std::vector<unsigned char> caches(bytes);
    if (!bytes || !GetLogicalProcessorInformationEx(RelationCache, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(caches.data()), &bytes))
    { why = "no cache information"; return out; }
    std::vector<GROUP_AFFINITY> l3;
    for (DWORD at = 0; at < bytes;)
    {
        auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(caches.data() + at);
        if (info->Relationship == RelationCache && info->Cache.Level == 3) l3.push_back(info->Cache.GroupMask);
        at += info->Size;
    }
    if (l3.size() < 2) { why = "one last-level cache, every core alike"; return out; }
    PROCESSOR_NUMBER now{};
    GetCurrentProcessorNumberEx(&now);
    for (const GROUP_AFFINITY& mask : l3)
    {
        if (mask.Group != now.Group || !(mask.Mask & (KAFFINITY(1) << now.Number))) continue;
        for (const Set& s : sets) if (s.group == mask.Group && (mask.Mask & (KAFFINITY(1) << s.index))) out.push_back(s.id);
        why = "the game thread's L3 cache";
        return out;
    }
    why = "the game thread's core not found in an L3 cache";
    return out;
}
// Game thread: the game thread and the render thread `renderTid` get the cores chosen above.
static void PlaceCriticalThreads(DWORD renderTid)
{
    const char* why = "";
    const std::vector<ULONG> sets = CriticalCpuSets(why);
    if (sets.empty()) { Log("scheduling: game and render threads left to Windows (%s)", why); return; }
    const BOOL game = SetThreadSelectedCpuSets(GetCurrentThread(), sets.data(), ULONG(sets.size()));
    BOOL render = FALSE;
    if (HANDLE h = OpenThread(THREAD_SET_LIMITED_INFORMATION, FALSE, renderTid))
    {
        render = SetThreadSelectedCpuSets(h, sets.data(), ULONG(sets.size()));
        CloseHandle(h);
    }
    Log("scheduling: game and render threads on %zu logical processors (%s): game %s, render %s", sets.size(), why,
        game ? "set" : "failed", render ? "set" : "failed");
    if (const G64Core* core = g_core.load(std::memory_order_acquire)) core->TeamPlace();     // the frame helpers take the other cores
}

// The engine's job pool (vstdlib g_pThreadPool) sizes itself in CThreadPool::Start
// (rva 7B80): logical processors minus one, cut to 3 workers unless -threads is given.
// Report the live count so the limit is measured before anything changes it. The pool's
// count getter (rva 85C0) is "mov eax,[rcx+148h]; ret"; the field is read directly after
// checking those bytes. Measured Dec 2026 on 16 logical processors: 3 workers.
static void LogThreadPool()
{
    HMODULE vs = GetModuleHandleW(L"vstdlib.dll");
    auto pp = vs ? reinterpret_cast<void**>(GetProcAddress(vs, "g_pThreadPool")) : nullptr;
    static const unsigned char code[] = { 0x8B, 0x81, 0x48, 0x01, 0x00, 0x00, 0xC3 };
    if (!pp || !*pp || memcmp(reinterpret_cast<unsigned char*>(vs) + 0x85C0, code, sizeof code))
    { Log("thread pool: unknown vstdlib build; not read"); return; }
    SYSTEM_INFO si; GetSystemInfo(&si);
    Log("thread pool: %d workers on %lu logical processors", *reinterpret_cast<int*>(static_cast<char*>(*pp) + 0x148), si.dwNumberOfProcessors);
}

// ---- running work on the game thread ------------------------------------------------
// LuaJIT may only be touched from the game thread. (An earlier version called lua_sethook
// from our own thread; it raced with the GC and left LuaJIT's hookmask stuck, which
// switched off hooks and new JIT traces until the game restarted.) Instead the first
// instruction of lua_pcall jumps to PcallEntry (thunk.asm), which saves every register,
// calls PcallPre on the calling thread and continues into lua_pcall unchanged. GMod calls
// lua_pcall for every hook it runs, so this fires many times per frame.

extern "C" uint64_t g_pcallTramp = 0;        // original first instruction + jmp back
extern "C" void PcallEntry();
static unsigned char* g_pcallAt;             // lua_pcall
static uint64_t g_pcallOrig;                 // its first 8 bytes
static DWORD g_gameTid;

// ---- Engine frame profiler (tier0 VProf) ----------------------------------------------
// The engine and client are full of named VPROF scopes ("CViewRender::DrawOpaqueRenderables",
// "CL_ReadPackets", ...) that only record while tier0's profiler is on. We switch it on
// (what the vprof_on command does) and every 30 s log its tree: exact inclusive time per
// named stage on the game thread. Runs on the game thread only.
using VpVoid = void (*)(void*);
using VpBool = bool (*)(void*);
using VpPtr = void* (*)(void*);
using VpStr = const char* (*)(void*);
using VpDbl = double (*)(void*);
using VpInt = int (*)(void*);
static struct { void* prof; VpVoid start, stop; VpBool enabled; VpPtr root, child, sibling; VpStr name; VpDbl total, prev; VpInt calls, prevCalls, frames; } g_vp;
static bool g_vpStarted;
static bool g_vpRec;           // the scopes are recorded by vprofrec.h, and g_vp reads its tree
static void* g_vpEndframe;     // the Mat_ThreadedEndframe node, once found
static bool OptionOn(const char* key);
namespace sessionmodule      // session/module.h: the recording of every session of play
{
static bool Wanted();
static bool Records();
static void Start();
static void Stop();
static void StagesRefused(const char* why);
static void FrameWithoutScopes();
static void FrameWithoutProfiler();
static void NoteLuaHeap(lua_State* L);
static void HurryUp();
static void FinishAtExit();
}
// The profiler is the frame clock of what works once per frame, so it is switched on when one of these is: the hitch report
// and the overlay's frame times (fast_profiler), the session recording, the low-resolution textures' return to full size,
// and the paced collector of the new VM.
static bool ProfilerWanted()
{
    return OptionOn("fast_profiler") || sessionmodule::Wanted() || OptionOn("texture_lowres") || (OptionOn("gc_pacing") && OptionOn("lua_vm"));
}
// The profiler's frame count for the watcher threads (WatchedFrames), set while VprofStart's Start stands. tier0's and
// our own count are both a plain load, and both functions stay in memory after the profiler is stopped.
static std::atomic<VpInt> g_watchCount{nullptr};
static void* g_watchProf;
struct VpLast { double ms; long long calls; };
static std::unordered_map<void*, VpLast> g_vpLast;
static int g_vpFrames;

static bool VprofResolve()
{
    if (g_vp.prof) return true;
    HMODULE t0 = GetModuleHandleW(L"tier0.dll");
    if (!t0) return false;
    auto get = [&](const char* n) { return reinterpret_cast<void*>(GetProcAddress(t0, n)); };
    g_vp.prof = get("g_VProfCurrentProfile");
    g_vp.start = reinterpret_cast<VpVoid>(get("?Start@CVProfile@@QEAAXXZ"));
    g_vp.stop = reinterpret_cast<VpVoid>(get("?Stop@CVProfile@@QEAAXXZ"));
    g_vp.enabled = reinterpret_cast<VpBool>(get("?IsEnabled@CVProfile@@QEBA_NXZ"));
    g_vp.root = reinterpret_cast<VpPtr>(get("?GetRoot@CVProfile@@QEAAPEAVCVProfNode@@XZ"));
    g_vp.frames = reinterpret_cast<VpInt>(get("?NumFramesSampled@CVProfile@@QEAAHXZ"));
    g_vp.child = reinterpret_cast<VpPtr>(get("?GetChild@CVProfNode@@QEAAPEAV1@XZ"));
    g_vp.sibling = reinterpret_cast<VpPtr>(get("?GetSibling@CVProfNode@@QEAAPEAV1@XZ"));
    g_vp.name = reinterpret_cast<VpStr>(get("?GetName@CVProfNode@@QEAAPEBDXZ"));
    g_vp.total = reinterpret_cast<VpDbl>(get("?GetTotalTime@CVProfNode@@QEAANXZ"));
    g_vp.calls = reinterpret_cast<VpInt>(get("?GetTotalCalls@CVProfNode@@QEAAHXZ"));
    g_vp.prev = reinterpret_cast<VpDbl>(get("?GetPrevTime@CVProfNode@@QEAANXZ"));
    g_vp.prevCalls = reinterpret_cast<VpInt>(get("?GetPrevCalls@CVProfNode@@QEAAHXZ"));
    if (!g_vp.prof || !g_vp.start || !g_vp.stop || !g_vp.enabled || !g_vp.root || !g_vp.frames || !g_vp.child ||
        !g_vp.sibling || !g_vp.name || !g_vp.total || !g_vp.calls || !g_vp.prev || !g_vp.prevCalls)
    {
        g_vp = {};
        Log("vprof: tier0 exports not found");
        return false;
    }
    return true;
}

static VOID CALLBACK OnModuleNotice(ULONG reason, const void*, void*)
{
    constexpr ULONG Unloading = 2;      // LDR_DLL_NOTIFICATION_REASON_UNLOADED: sent while the module is still mapped
    if (reason == Unloading) vprofrec::BeforeUnload();
}

// Option fast_profiler=1 (vprofrec.h): our own recording behind tier0's profiler entry points.
// Game thread. With the profiler off nothing is inside those functions. With it on for somebody else, the game thread is not inside
// them here, and other threads leave them at once (they are not the profiler's target); from the next outermost scope on both record.
static void InstallVprofRec()
{
    if (!OptionOn("fast_profiler") && !sessionmodule::Wanted()) return;
    static void* notices;
    using Register = LONG(NTAPI*)(ULONG, decltype(&OnModuleNotice), void*, void**);
    if (const auto reg = reinterpret_cast<Register>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification")); reg && !notices)
        reg(0, OnModuleNotice, nullptr, &notices);
    static unsigned char* mem;
    HMODULE t0 = GetModuleHandleW(L"tier0.dll");
    if (!mem) mem = AllocNear(reinterpret_cast<unsigned char*>(t0), vprofrec::StubSize);
    if (g_tscMs == 0) g_tscMs = CalibrateTsc();
    const char* why = mem ? vprofrec::Install(t0, mem, g_tscMs) : "no memory near the module";
    sessionmodule::StagesRefused(why);
    if (why) { Log("vprof: recorded by the engine (%s)", why); return; }
    g_vpRec = true;
    g_vp.root = vprofrec::Root; g_vp.child = vprofrec::Child; g_vp.sibling = vprofrec::Sibling;
    g_vp.name = vprofrec::Name; g_vp.frames = vprofrec::Frames;
    g_vp.total = vprofrec::TotalMs; g_vp.calls = vprofrec::TotalCalls;
    g_vp.prev = vprofrec::PrevMs; g_vp.prevCalls = vprofrec::PrevCalls;
}

static void VprofStop()
{
    if (!g_vpStarted) return;
    g_watchCount.store(nullptr, std::memory_order_release);
    g_vp.stop(g_vp.prof);
    g_vpStarted = false;
    if (g_vpRec) { vprofrec::g_w.own = 0; vprofrec::Uninstall(); g_vpRec = false; g_vpEndframe = nullptr; g_vp = {}; }   // resolved again at the next start
    Log("vprof: off");
}

struct VpRow { void* node; double ms; long long calls; };

static void VprofWalk(void* node, int depth, double rootMs, int frames)
{
    std::vector<VpRow> kids;
    for (void* c = g_vp.child(node); c; c = g_vp.sibling(c))
    {
        double ms = g_vp.total(c);
        long long calls = g_vp.calls(c);
        auto& last = g_vpLast[c];
        kids.push_back({ c, ms - last.ms, calls - last.calls });
        last = { ms, calls };
    }
    std::sort(kids.begin(), kids.end(), [](const VpRow& a, const VpRow& b) { return a.ms > b.ms; });
    for (auto& k : kids)
    {
        bool show = depth < 14 && k.ms >= rootMs * 0.005;
        if (show)
            Log("vprof %*s%-*s %6.2f ms/frame %5.1f%%  %7.1f calls/frame", depth * 2, "", 52 - depth * 2,
                g_vp.name(k.node), k.ms / frames, 100.0 * k.ms / rootMs, static_cast<double>(k.calls) / frames);
        // always walk, so every node's totals stay current for the next window
        VprofWalk(k.node, depth + 1, show ? rootMs : 1e300, frames);
    }
}

static void VprofReportGuarded(double rootMs, int frames)
{
    __try { VprofWalk(g_vp.root(g_vp.prof), 0, rootMs, frames); }
    __except (EXCEPTION_EXECUTE_HANDLER) { Log("vprof: walk failed, turning it off"); VprofStop(); }
}

static void VprofStart()
{
    if (g_vpStarted) return;
    sessionmodule::Start();
    if (!VprofResolve()) { sessionmodule::StagesRefused("tier0.dll has no profiler we know"); return; }
    if (g_vp.enabled(g_vp.prof)) Log("vprof: already on (someone else started it): recorded alongside");
    // the profiler counts who has it on: it stays on for us when the other one stops, and the other way round
    InstallVprofRec();
    vprofrec::g_w.own = 1;
    g_vp.start(g_vp.prof);
    g_vpStarted = true;
    g_vpFrames = g_vp.frames(g_vp.prof);
    g_watchProf = g_vp.prof;
    g_watchCount.store(g_vp.frames, std::memory_order_release);
    // Baseline of every node: the profile keeps totals from before (an earlier instance's
    // session, or time spent while someone else had it on), which the first report would
    // otherwise divide by its own frame count.
    g_vpLast.clear();
    g_vpLast[g_vp.root(g_vp.prof)].ms = g_vp.total(g_vp.root(g_vp.prof));
    VprofReportGuarded(1e300, 1);
    Log("vprof: on (target thread %llu, game thread %lu, %s)",
        *reinterpret_cast<unsigned long long*>(static_cast<char*>(g_vp.prof) + 0x2200), GetCurrentThreadId(),
        g_vpRec ? "own recording" : "the engine's recording");
}

static void VprofReport()
{
    if (!g_vp.prof || !g_vp.enabled(g_vp.prof) || sessionmodule::Records()) return;
    void* root = g_vp.root(g_vp.prof);
    int frames = g_vp.frames(g_vp.prof) - g_vpFrames;
    g_vpFrames += frames;
    double rootTotal = g_vp.total(root);
    auto& last = g_vpLast[root];
    double rootMs = rootTotal - last.ms;
    last.ms = rootTotal;
    if (frames <= 0 || rootMs <= 0) return;
    Log("vprof: %d frames, %.2f ms/frame on the game thread (%.1f fps); stages >= 0.5%%:", frames, rootMs / frames,
        1000.0 * frames / rootMs);
    VprofReportGuarded(rootMs, frames);
}

// ---- Hitch report -------------------------------------------------------------------------
// Every frame of 30 ms or more is logged with the stages that made it slow: the engine
// profiler keeps each node's time for the last frame (GetPrevTime), and the timed call
// sites are compared with their totals at the previous frame. Checked once per frame on
// the game thread (at the first lua_pcall after the engine marked a new frame).
// A frame is logged with its stages when it is at least 10 ms and at least 2.5 times the
// usual frame of the moment: in a scene that runs at 20 ms per frame, 20 ms is not a
// stutter but 50 ms is.
constexpr double HitchMinMs = 10.0;
constexpr double SlowFrameMs = 50.0;     // a frame this long logs every thread's stages (the goal: none after load)
static double g_usualMs;                    // smoothed frame time, stutters excluded
static bool IsHitch(double ms) { return ms >= HitchMinMs && (g_usualMs <= 0 || ms >= g_usualMs * 2.5); }
static uint64_t g_siteTicksAtFrame[MaxSites];
static int g_hitchFrames, g_hitchLogged;
static double g_hitchWorstMs;

static void HitchWalk(void* node, int depth, double minMs)
{
    std::vector<std::pair<double, void*>> kids;
    for (void* c = g_vp.child(node); c; c = g_vp.sibling(c))
    {
        double ms = g_vp.prev(c);
        if (ms >= minMs) kids.push_back({ ms, c });
    }
    std::sort(kids.begin(), kids.end(), [](auto& a, auto& b) { return a.first > b.first; });
    for (auto& [ms, c] : kids)
    {
        Log("hitch   %*s%-*s %7.1f ms  %4d calls", depth * 2, "", 50 - depth * 2, g_vp.name(c), ms, g_vp.prevCalls(c));
        if (depth < 12) HitchWalk(c, depth + 1, minMs);
    }
}

static void HitchWalkGuarded(void* root, double minMs)
{
    __try { HitchWalk(root, 0, minMs); }
    __except (EXCEPTION_EXECUTE_HANDLER) { Log("hitch: profiler walk failed"); }
}

// ---- File-open log (option diag_file_opens=1) ---------------------------------------------
// Diagnostic: wraps IBaseFileSystem::Open of CFileSystem_Stdio (vtable slot at
// filesystem_stdio B3C80) and records every open the game thread makes in the current
// frame: name, search path id, time, found or not. A hitch frame lists the slowest ones.
struct OpenRec { char name[100]; char pathId[16]; float ms; bool ok; };
static OpenRec g_opens[768];
static int g_nOpens, g_openCount, g_openFailed;
static uint64_t g_openTicks, g_openFailTicks;
static uint64_t g_openTotCount, g_openTotFailed, g_openTotTicks, g_openTotFailTicks;
using OpenFn = void* (*)(void*, const char*, const char*, const char*);
static OpenFn g_origOpen;
static void** g_openSlot;

static void* OpenHook(void* self, const char* name, const char* options, const char* pathId)
{
    if (GetCurrentThreadId() != g_gameTid) return g_origOpen(self, name, options, pathId);
    uint64_t t0 = __rdtsc();
    void* h = g_origOpen(self, name, options, pathId);
    uint64_t t = __rdtsc() - t0;
    g_openCount++; g_openTicks += t;
    if (!h) { g_openFailed++; g_openFailTicks += t; }
    if (g_nOpens < 768)
    {
        OpenRec& r = g_opens[g_nOpens++];
        size_t n = name ? strlen(name) : 0;
        strncpy_s(r.name, name ? name + (n > 99 ? n - 99 : 0) : "(null)", _TRUNCATE);
        strncpy_s(r.pathId, pathId ? pathId : "(any)", _TRUNCATE);
        r.ms = static_cast<float>(t / g_tscMs); r.ok = h != nullptr;
    }
    return h;
}

static bool OptionOn(const char* key);

static void InstallOpenLog()   // game thread, before the timing sites are patched
{
    if (g_openSlot || !OptionOn("diag_file_opens")) return;
    auto fs = StockModule(L"filesystem_stdio.dll");
    if (!fs) return;
    auto slot = reinterpret_cast<void**>(fs + 0xB3C80);
    DWORD old;
    if (*slot != fs + 0x1EEE0 || !VirtualProtect(slot, 8, PAGE_READWRITE, &old)) { Log("file-open log: slot differs from the known build"); return; }
    g_origOpen = reinterpret_cast<OpenFn>(*slot);
    InterlockedExchangePointer(slot, reinterpret_cast<void*>(&OpenHook));
    VirtualProtect(slot, 8, old, &old);
    g_openSlot = slot;
    Log("file-open log: on");
}

static void RemoveOpenLog()
{
    DWORD old;
    if (!g_openSlot || *g_openSlot != reinterpret_cast<void*>(&OpenHook) || !VirtualProtect(g_openSlot, 8, PAGE_READWRITE, &old)) return;
    InterlockedExchangePointer(g_openSlot, reinterpret_cast<void*>(g_origOpen));
    VirtualProtect(g_openSlot, 8, old, &old);
    g_openSlot = nullptr;
}

static void OpenLogFrame(bool hitch)
{
    if (!g_openSlot) return;
    if (hitch && g_openCount)
    {
        Log("hitch   file opens: %d (%d not found), %.1f ms (%.1f ms on not-found)", g_openCount, g_openFailed,
            g_openTicks / g_tscMs, g_openFailTicks / g_tscMs);
        std::sort(g_opens, g_opens + g_nOpens, [](const OpenRec& a, const OpenRec& b) { return a.ms > b.ms; });
        for (int i = 0; i < g_nOpens && i < 14; i++)
            Log("hitch     %6.2f ms %-9s %-6s %s", g_opens[i].ms, g_opens[i].ok ? "found" : "NOT FOUND", g_opens[i].pathId, g_opens[i].name);
    }
    g_openTotCount += g_openCount; g_openTotFailed += g_openFailed; g_openTotTicks += g_openTicks; g_openTotFailTicks += g_openFailTicks;
    g_nOpens = g_openCount = g_openFailed = 0; g_openTicks = g_openFailTicks = 0;
}

static void (*g_texFrame)();
// ---- Telemetry for the overlay and benchmarks (telemetry.h) -------------------------------
// Named shared memory, written by this module only: one record per game frame and events.
// gthruster64.exe reads it without an ETW session or administrator rights.
static bool SafeMode();
static telemetry::Block* g_tm;
static HANDLE g_tmMap;
// The first line of the install's version.txt next to the module; the text stays as it is when there is no such file.
static void ReadInstallVersion(char* text, int size)
{
    wchar_t path[MAX_PATH]; swprintf_s(path, L"%sversion.txt", g_dir);
    if (FILE* file = nullptr; _wfopen_s(&file, path, L"r") == 0 && file)
    {
        if (fgets(text, size, file)) text[strcspn(text, "\r\n")] = 0;
        fclose(file);
    }
}
// One line that names the build in every log. Two builds can carry the same version (a local package and the GitHub build
// of it); the link stamp in the module's own PE header tells them apart.
static void LogBuild()
{
    char version[64] = "unknown";
    ReadInstallVersion(version, int(sizeof version));
    const auto base = reinterpret_cast<const unsigned char*>(g_self);
    const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    Log("build: version %s, module link stamp %08lX", version, nt->FileHeader.TimeDateStamp);
}
static void TelemetryOpen()
{
    if (g_tm) return;
    wchar_t name[64];
    telemetry::BlockName(name, 64, GetCurrentProcessId());
    g_tmMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(sizeof(telemetry::Block)), name);
    if (!g_tmMap) return;
    auto* b = static_cast<telemetry::Block*>(MapViewOfFile(g_tmMap, FILE_MAP_WRITE, 0, 0, sizeof(telemetry::Block)));
    if (!b) { CloseHandle(g_tmMap); g_tmMap = nullptr; return; }
    telemetry::Header& h = b->header;
    h.version = telemetry::Version;
    h.frameCapacity = telemetry::FrameCapacity; h.eventCapacity = telemetry::EventCapacity;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); h.qpcFrequency = f.QuadPart;
    h.processId = GetCurrentProcessId();
    ReadInstallVersion(h.moduleVersion, int(sizeof h.moduleVersion));
    char build[32] = {};
    if (GetEnvironmentVariableA("GTHRUSTER64_GAME_BUILD", build, sizeof build)) memcpy(h.gameBuild, build, sizeof build);
    else strcpy_s(h.gameBuild, SafeMode() ? "untested" : "");
    h.flags = SafeMode() ? telemetry::FlagSafeMode : 0;
    MemoryBarrier();
    h.magic = telemetry::Magic;
    g_tm = b;
}
static void TelemetryFlags(uint32_t set, bool on)
{
    if (g_tm) g_tm->header.flags = on ? (g_tm->header.flags | set) : (g_tm->header.flags & ~set);
}
// An event (any thread): the slot is claimed atomically, written, then its seq published.
extern "C" void GtTelemetryEvent(uint32_t kind, float ms, int32_t a, int32_t b, const char* name)
{
    if (!g_tm) return;
    int64_t i = InterlockedIncrement64(&g_tm->header.eventCount) - 1;
    telemetry::Event& e = g_tm->events[size_t(i % telemetry::EventCapacity)];
    e.seq = -1;
    MemoryBarrier();
    LARGE_INTEGER q; QueryPerformanceCounter(&q);
    e.qpc = q.QuadPart; e.kind = kind; e.ms = ms; e.a = a; e.b = b;
    strncpy_s(e.name, name ? name : "", _TRUNCATE);
    MemoryBarrier();
    e.seq = i;
}
// Renderer figures for the frame being finished, filled by the D3D12 shader API (sa12) when it
// serves the game; zero otherwise.
extern "C" void Sa12FrameStats(telemetry::Frame& f);                                     // sa12/shaderapi12.cpp
extern "C" void Sa12LiveState(int* compiling, int* queued, int* shaders, int* pipelines, char* now, size_t nowSize);
extern "C" void Sa12SetShaderEvents(void (*sink)(uint32_t, float, int, int, const char*));
extern "C" DWORD Sa12PresentThread();
extern "C" void Sa12SetSwitches(bool constantReuse, bool depthOnlyDraws, bool textureHeaps);
extern "C" void Sa12SetWarmup(bool on, const wchar_t* dir);
extern "C" void Sa12SetImageQuality(bool antiAlias, bool mipBias, bool shadowRes, bool ssao, bool softShadows, bool hdrTonemap, bool reversedZ);
extern "C" void Sa12SetGpuFlex(bool on);
extern "C" void Sa12SetHdr(bool on);
extern "C" void Sa12SetRenderScale(int percent);
static std::atomic<bool> g_sa12On;
using RenderStatsFn = void (*)(telemetry::Frame&);
static std::atomic<RenderStatsFn> g_renderStats{ nullptr };
extern "C" void GtTelemetrySetRenderStats(RenderStatsFn f) { g_renderStats = f; }
// Our material system (g64render.dll serving the game, mod_materialsystem): its render queue's figures. The renderer is
// looked up by name, not called through the delay-load import, so a game without it never loads it.
using QueueStateFn = bool (*)(uint64_t* waitNanoseconds, uint64_t* waits, uint64_t* executeNanoseconds, unsigned long* renderThreadId);
static QueueStateFn g_queueState;
static std::atomic<DWORD> g_queueRenderTid{ 0 };
static DWORD QueueRenderThread() { return g_queueRenderTid.load(std::memory_order_relaxed); }
// The figures of this frame: the game thread's wait for the render thread since the last frame. On the first frame it is
// seen, the renderer's telemetry and the profile of the render thread are turned on (the shader API's own arming callback
// only runs where the stock material system loads shaderapidx9.dll).
static telemetry::Frame g_lastFrame;   // the frame TelemetryFrame finished last: the hitch report's renderer line
static bool OurQueueFrame(telemetry::Frame& r)
{
    static int lookups = 0;
    if (!g_queueState && lookups < 600 && (++lookups % 60) == 1)
        if (HMODULE m = GetModuleHandleW(L"g64render.dll"))
            g_queueState = reinterpret_cast<QueueStateFn>(GetProcAddress(m, "G64RenderQueueState"));
    if (!g_queueState) return false;
    uint64_t waitNs = 0, waits = 0, busyNs = 0;
    unsigned long tid = 0;
    if (!g_queueState(&waitNs, &waits, &busyNs, &tid)) return false;
    static uint64_t lastWaitNs = 0, lastBusyNs = 0;
    static bool seen = false;
    if (!seen)
    {
        seen = true;
        lastWaitNs = waitNs;
        lastBusyNs = busyNs;
        g_sa12On = true;
        g_tm->header.renderer = telemetry::RendererD3D12;
        Log("telemetry: our material system draws the game: renderer figures and the wait for the render thread on");
    }
    // the render thread stores its id once it runs: asked again until it is there
    if (tid && !g_queueRenderTid.load(std::memory_order_relaxed))
    {
        g_queueRenderTid = tid;
        profiler::SetRenderThreadSource(QueueRenderThread);
        TelemetryFlags(telemetry::FlagRenderThread, true);
        Log("telemetry: the profile samples the render thread (%lu) too", tid);
        PlaceCriticalThreads(tid);
    }
    r.renderWaitMs = float(double(waitNs - lastWaitNs) / 1e6);
    lastWaitNs = waitNs;
    // The busy total is the time in jobs less the idle time inside them, and the idle time is counted before its job ends: it can
    // go back for a frame.
    if (busyNs > lastBusyNs)
    {
        r.renderBusyMs = float(double(busyNs - lastBusyNs) / 1e6);
        lastBusyNs = busyNs;
    }
    return true;
}
// The pictures generated since the last frame, for the overlay and the benchmark, and what the log says about them. After
// OurQueueFrame: frames are generated under our material system only.
static session::GeneratedFramesLog g_generatedFramesLog{ Log };
static uint32_t GeneratedInFrame()
{
    using StateFn = void (*)(G64FrameGenerationState*);
    static const StateFn ask = []
    {
        const HMODULE render = GetModuleHandleW(L"g64render.dll");
        return render ? reinterpret_cast<StateFn>(GetProcAddress(render, "Sa12FrameGenerationState")) : nullptr;
    }();
    if (!ask) return 0;
    // Without AMD's swap chain nothing is generated, and the renderer asks Windows for the monitor's mode at every call: too much for
    // every frame of a game that has the option off.
    constexpr uint64_t AskWithoutChainMs = 5000;
    static G64FrameGenerationState state{};
    static uint64_t askedAt = 0;
    const uint64_t now = GetTickCount64();
    if (state.chain || !askedAt || now - askedAt >= AskWithoutChainMs)
    {
        ask(&state);
        askedAt = now;
    }
    return g_generatedFramesLog.Frame(state, g_tm->header.map, now);
}
static void* FindVpNode(void* node, const char* name, int depth)
{
    if (!node || depth > 14) return nullptr;
    const char* n = g_vp.name(node);
    if (n && !strcmp(n, name)) return node;
    for (void* c = g_vp.child(node); c; c = g_vp.sibling(c))
        if (void* f = FindVpNode(c, name, depth + 1)) return f;
    return nullptr;
}
// The map in the header follows the engine: named when a map is up, empty in the menu. The start of a load names it earlier
// (loadscreen::g_onMap), before the client has a level, so nothing is cleared while a load runs.
static void TelemetryMap()
{
    static sa12::EngineState engine;
    char map[64];
    const auto state = engine.Read(map);
    if (state == sa12::EngineState::Unknown || (state == sa12::EngineState::Menu && loadscreen::Loading())) return;
    if (char* shown = g_tm->header.map; _stricmp(shown, map)) strcpy_s(shown, sizeof g_tm->header.map, map);
}

// One game frame (game thread, from HitchCheck): its time, the game thread's busy time and the
// wait for the render thread, plus the renderer's figures.
static void TelemetryFrame(double gameMs)
{
    if (!g_tm) return;
    profiler::SetGameThread();   // the thread the F10 profile samples
    TelemetryMap();
    static LARGE_INTEGER last{};
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    int64_t seq = g_tm->header.frameCount;
    telemetry::Frame& f = g_tm->frames[size_t(seq % telemetry::FrameCapacity)];
    f.seq = -1;
    MemoryBarrier();
    telemetry::Frame r{};
    r.qpcEnd = now.QuadPart;
    r.frameMs = last.QuadPart ? float(double(now.QuadPart - last.QuadPart) * 1000.0 / double(g_tm->header.qpcFrequency)) : 0.0f;
    r.gameMs = float(gameMs);
    r.gcMs = float(g_frameGcMs);
    static int searches = 0;
    const bool ourQueue = OurQueueFrame(r);
    if (ourQueue) r.generated = GeneratedInFrame();
    if (!ourQueue && !g_vpEndframe && searches < 600 && (++searches % 60) == 1)
    {
        g_vpEndframe = FindVpNode(g_vp.root(g_vp.prof), "Mat_ThreadedEndframe", 0);
        if (g_vpEndframe && g_vpRec) vprofrec::Watch(g_vpEndframe);
    }
    if (!ourQueue && g_vpEndframe) r.renderWaitMs = float(g_vp.prev(g_vpEndframe));
    if (RenderStatsFn rs = g_renderStats.load()) rs(r);
    if (g_sa12On)
    {
        // the D3D12 shader API's figures for this frame and its live shader state
        Sa12FrameStats(r);
        int compiling = 0, queued = 0, shaders = 0, pipelines = 0;
        char compilingNow[96];
        Sa12LiveState(&compiling, &queued, &shaders, &pipelines, compilingNow, sizeof compilingNow);
        g_tm->header.shadersCompiling = compiling; g_tm->header.shadersQueued = queued;
        g_tm->header.shadersTotal = shaders; g_tm->header.pipelinesTotal = pipelines;
        memcpy(const_cast<char*>(g_tm->header.compilingNow), compilingNow, sizeof compilingNow);
    }
    last = now;
    r.seq = -1;
    g_lastFrame = r;
    f = r;
    MemoryBarrier();
    f.seq = seq;
    g_tm->header.frameCount = seq + 1;
}

// While its window is not in front the engine limits the frame rate on purpose (fps_max_nofocus, 50 ms frames where this was seen):
// slow, and no hitch.
static bool GameWindowInFront()
{
    DWORD owner = 0;
    const HWND front = GetForegroundWindow();
    return front && GetWindowThreadProcessId(front, &owner) && owner == GetCurrentProcessId();
}

static void HitchCheck()
{
    if (!g_vp.prof || !g_vpStarted) { sessionmodule::FrameWithoutProfiler(); return; }
    static int lastFrame = -1;
    int frame = g_vp.frames(g_vp.prof);
    if (frame == lastFrame) return;
    bool first = lastFrame < 0;
    lastFrame = frame;
    if (g_gcPacing) NewVmGcFrame();
    sessionmodule::FrameWithoutScopes();
    sessionmodule::NoteLuaHeap(g_L.load());                  // called from its lua_pcall, so it lives
    const bool inSessionFile = sessionmodule::Records();     // the stages and the renderer's part of slow frames then stay out of the log
    if (g_texFrame) g_texFrame();   // a new frame has begun: the place to bring textures to full size
    double ms = g_vp.prev(g_vp.root(g_vp.prof));
    // While the window is in the background the engine slows its frames on purpose (fps_max_nofocus): those long frames are
    // neither slow-frame reports nor hitches.
    const bool inFront = GameWindowInFront();
    const bool hitch = !first && IsHitch(ms) && (ms < SlowFrameMs || inFront);
    if (const G64Core* c = g_core.load(std::memory_order_acquire))
    {
        static bool gameThreadNamed = false;
        if (!gameThreadNamed)
        {
            c->ProfNameThread("game");
            gameThreadNamed = true;
        }
        c->TeamRest(!inFront || loadscreen::g_load.active || loadscreen::Loading());
        const bool report = !first && !inSessionFile && (ms < SlowFrameMs || inFront);
        c->ProfFrame(report ? ms : 0.0, SlowFrameMs);   // unreported frames still empty the scopes
    }
    g_frameGcMs = 0;
    if (g_vmSite0 >= 0 && g_tscMs > 0)
    {
        uint64_t gcTicks = 0;
        for (int p : { int(NvStep), int(NvFullGc) }) gcTicks += g_sites[g_vmSite0 + p].ticks.load() - g_siteTicksAtFrame[g_vmSite0 + p];
        g_frameGcMs = gcTicks / g_tscMs;
        if (!first)
        {
            GcFrames& w = g_gcFrames;
            w.frames++; w.ms += g_frameGcMs;
            if (g_frameGcMs > w.worst) w.worst = g_frameGcMs;
            w.over1 += g_frameGcMs >= 1.0; w.over2 += g_frameGcMs >= 2.0; w.over5 += g_frameGcMs >= 5.0;
        }
    }
    if (!first) TelemetryFrame(ms);
    // Stutters count too, but capped, so the usual value follows a scene that has become
    // slower instead of calling every frame of it a stutter.
    if (!first) { double m = g_usualMs > 0 && ms > g_usualMs * 1.5 ? g_usualMs * 1.5 : ms; g_usualMs = g_usualMs <= 0 ? m : g_usualMs * 0.95 + m * 0.05; }
    if (hitch)
    {
        g_hitchFrames++;
        if (ms > g_hitchWorstMs) g_hitchWorstMs = ms;
        {
            // the slowest top-level stage names the hitch for the overlay
            void* worst = nullptr; double worstMs = 0;
            for (void* c = g_vp.child(g_vp.root(g_vp.prof)); c; c = g_vp.sibling(c))
                if (g_vp.prev(c) > worstMs) { worstMs = g_vp.prev(c); worst = c; }
            GtTelemetryEvent(telemetry::EventHitch, float(ms), frame, 0, worst ? g_vp.name(worst) : "");
        }
        if (g_hitchLogged < 25 && !inSessionFile)   // per 30 s window: loading screens can produce hundreds
        {
            g_hitchLogged++;
            Log("hitch: %.1f ms frame (frame %d); stages >= %.1f ms:", ms, frame, (std::max)(1.0, ms * 0.03));
            HitchWalkGuarded(g_vp.root(g_vp.prof), (std::max)(1.0, ms * 0.03));
            if (g_sa12On && g_tm)
            {
                // the render thread and the GPU in this frame: the engine's scopes do not see them
                const telemetry::Frame& t = g_lastFrame;
                Log("hitch   [renderer] game thread waited for the render thread %.1f ms; render thread busy %.1f ms: draws %.1f ms (recording %.1f), "
                    "present %.1f ms, GPU wait %.1f ms, pipelines made %.1f ms (%u); GPU busy %.1f ms (a frame two or three back); %u draws",
                    t.renderWaitMs, t.renderBusyMs, t.drawMs, t.recordMs, t.presentMs, t.gpuWaitMs, t.pipelineMs, t.pipelinesMade, t.gpuMs, t.draws);
            }
            for (int i = 0; i < g_nSites; i++)
            {
                double siteMs = (g_sites[i].ticks.load() - g_siteTicksAtFrame[i]) / g_tscMs;
                if (siteMs >= 1.0) Log("hitch   [timed] %-40s %7.1f ms", g_sites[i].label, siteMs);
            }
        }
    }
    // What the whole process read from files during the frame: tells bulk reading (many
    // megabytes) from per-call overhead (many small reads). Asking Windows for the counters
    // takes 0.035 ms, so it is done after a slow frame and otherwise every 16th one; the line
    // says how many quick frames before the slow one are in it.
    static IO_COUNTERS ioAtFrame;
    static int ioFrames;
    if (!inSessionFile && (hitch || ++ioFrames >= 16))
    {
        IO_COUNTERS io = {};
        GetProcessIoCounters(GetCurrentProcess(), &io);
        if (hitch && g_hitchLogged <= 25 && io.ReadOperationCount != ioAtFrame.ReadOperationCount)
            Log("hitch   [process] file reads: %.1f MB in %llu operations (with the %d frames before)",
                (io.ReadTransferCount - ioAtFrame.ReadTransferCount) / 1048576.0,
                static_cast<unsigned long long>(io.ReadOperationCount - ioAtFrame.ReadOperationCount), ioFrames);
        ioAtFrame = io;
        ioFrames = 0;
    }
    OpenLogFrame(hitch && g_hitchLogged <= 25);
    for (int i = 0; i < g_nSites; i++) g_siteTicksAtFrame[i] = g_sites[i].ticks.load();
}

static void HitchSummary()
{
    if (!g_vpStarted) return;
    if (g_hitchFrames) Log("hitches: %d stutter frames in the last 30 s (usual frame %.1f ms), worst %.1f ms (%d logged)", g_hitchFrames,
        g_usualMs, g_hitchWorstMs, g_hitchLogged);
    g_hitchFrames = g_hitchLogged = 0; g_hitchWorstMs = 0;
    if (g_openSlot)
    {
        Log("file opens (game thread, 30 s): %llu, %llu not found, %.0f ms total, %.0f ms on not-found", g_openTotCount, g_openTotFailed,
            g_openTotTicks / g_tscMs, g_openTotFailTicks / g_tscMs);
        g_openTotCount = g_openTotFailed = g_openTotTicks = g_openTotFailTicks = 0;
    }
}

// ---- Background model loading -------------------------------------------------------------
// Option async_models=1. The model cache can read mesh and animation files in the
// background instead of blocking the game thread, but the settings for it are hidden
// (docs/loading-pipeline.md). This calls the cache's own SetAsyncLoad for hardware data
// (which also covers vertex data) and animation blocks. Collision stays synchronous.
// Game thread only: it sets ConVars.
static bool OptionOn(const char* key);

static bool g_modelAsyncOn, g_modelAsyncFailed;   // failed: switched on but could not be applied
static volatile bool AsyncModelsRetired = true;     // see ApplyModelAsync
static void ApplyModelAsync()
{
    static bool done;
    if (done) return;
    done = true;
    // Retired after a crash in bone setup on 2026-12-15, on joining a server. That crash has
    // another cause (ikguard.h, docs/bone-setup-design.md), but this option was never measured.
    // Not applied whatever the options file says.
    if (AsyncModelsRetired)
    {
        if (OptionOn("async_models")) Log("async models: switched on in the options file but retired; left off");
        return;
    }
    if (!OptionOn("async_models")) return;
    auto dc = StockModule(L"datacache.dll");
    auto create = dc ? reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(reinterpret_cast<HMODULE>(dc), "CreateInterface")) : nullptr;
    void* cache = create ? create("MDLCache004", nullptr) : nullptr;
    if (!cache) { g_modelAsyncFailed = true; Log("async models: model cache interface not found"); return; }
    // CMDLCache::SetAsyncLoad of the known build, found by address and code in the vtable
    static const unsigned char code[] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x32, 0xDB, 0x41, 0x0F, 0xB6, 0xF8 };
    auto vt = *reinterpret_cast<unsigned char***>(cache);
    bool (*set)(void*, int, bool) = nullptr;
    for (int i = 0; i < 64 && InModule(vt[i], L"datacache.dll"); i++)
        if (vt[i] == dc + 0x133D0 && !memcmp(vt[i], code, sizeof code)) set = reinterpret_cast<bool (*)(void*, int, bool)>(vt[i]);
    if (!set) { g_modelAsyncFailed = true; Log("async models: SetAsyncLoad differs from the known build; left off"); return; }
    bool mesh = set(cache, 1, true), anims = set(cache, 3, true);
    Log("async models: on (mesh was %d, animations was %d)", mesh, anims);
    g_modelAsyncOn = true;
}

static bool OptionOn(const char* key);
// Option texture_lowres=1 (texstream.h). Redirects one call inside the texture file load,
// materialsystem 3EFAA "call 3C370", through a stub next to the module, and swaps Bind in
// CTexture's vtable (slot 30 at B6428). Textures load on the game thread only, and this
// runs there, so the call is never executing while it changes.
static unsigned char* g_texCall;      // address of the E8 instruction
static int g_texOrigRel;
static void** g_texBindSlot;
static uint64_t TexNow() { return __rdtsc(); }
static void TexStreamFrame();

static const char* InstallTexStream()
{
    auto ms = StockModule(L"materialsystem.dll");
    if (!ms) return WhyNoStock(L"materialsystem.dll", "our own materialsystem.dll is in use, the fix is for the game's own", "materialsystem.dll not loaded");
    unsigned char* call = ms + 0x3EFAA;
    int rel; memcpy(&rel, call + 1, 4);
    static const unsigned char prologue[] = { 0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x28 };
    if (call[0] != 0xE8 || call + 5 + rel != ms + 0x3C370 || memcmp(ms + 0x3C370, prologue, sizeof prologue))
        return "material system differs from the known build (or is already patched)";
    auto vt = reinterpret_cast<void**>(ms + 0xB6338);   // CTexture: 10 add ref, 11 release, 13 Download, 30 Bind
    if (vt[10] != ms + 0x3E600 || vt[11] != ms + 0x3D3B0 || vt[30] != ms + 0x3C0E0)
        return "texture class differs from the known build (or is already hooked)";
    unsigned char* stub = AllocNear(ms, 16);
    if (!stub) return "no memory near the module";
    stub[0] = 0x48; stub[1] = 0xB8;                               // mov rax, HookMipSkip
    void* hook = reinterpret_cast<void*>(&texstream::HookMipSkip);
    memcpy(stub + 2, &hook, 8);
    stub[10] = 0xFF; stub[11] = 0xE0;                             // jmp rax
    texstream::g_origMipSkip = reinterpret_cast<texstream::MipSkipFn>(ms + 0x3C370);
    DWORD old;
    if (!VirtualProtect(call, 5, PAGE_EXECUTE_READWRITE, &old)) return "could not unprotect the code";
    int newRel = static_cast<int>(stub - (call + 5));
    g_texOrigRel = rel;
    memcpy(call + 1, &newRel, 4);
    VirtualProtect(call, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), call, 5);
    g_texCall = call;
    g_texFrame = TexStreamFrame;
    texstream::g_origBind = reinterpret_cast<texstream::BindFn>(vt[30]);
    if (VirtualProtect(&vt[30], sizeof(void*), PAGE_READWRITE, &old))
    {
        InterlockedExchangePointer(&vt[30], reinterpret_cast<void*>(&texstream::HookBind));
        VirtualProtect(&vt[30], sizeof(void*), old, &old);
        g_texBindSlot = &vt[30];
    }
    return nullptr;
}

// Staged vertex fill (meshstage.h): the mesh lock and unlock calls of the strip-group
// build (studiorender 63990) are rewritten from "call [rax+90h]" / "call [rax+A8h]" to a
// direct call of our hooks, which call the same vtable slots themselves.
struct CallPatch { size_t rva; unsigned char bytes[6]; void* hook; unsigned char* at; };
static CallPatch g_meshPatches[] = {
    { 0x63AC9, { 0xFF, 0x90, 0x90, 0x00, 0x00, 0x00 }, reinterpret_cast<void*>(&meshstage::HookLock), nullptr },
    { 0x63ED2, { 0xFF, 0x90, 0xA8, 0x00, 0x00, 0x00 }, reinterpret_cast<void*>(&meshstage::HookUnlock), nullptr },
};
static bool g_meshStageOn;

static const char* InstallMeshStage()
{
    auto sr = StockModule(L"studiorender.dll");
    if (!sr) return WhyNoStock(L"studiorender.dll", "our own studiorender.dll is in use, which builds model meshes on workers itself", "studiorender.dll not loaded");
    for (CallPatch& c : g_meshPatches)
        if (memcmp(sr + c.rva, c.bytes, 6)) return "studiorender differs from the known build (or is already patched)";
    unsigned char* stubs = AllocNear(sr, 32);
    if (!stubs) return "no memory near the module";
    for (size_t i = 0; i < 2; i++)
    {
        unsigned char* st = stubs + 16 * i;
        st[0] = 0x48; st[1] = 0xB8;                                   // mov rax, hook
        memcpy(st + 2, &g_meshPatches[i].hook, 8);
        st[10] = 0xFF; st[11] = 0xE0;                                 // jmp rax
    }
    for (size_t i = 0; i < 2; i++)
    {
        unsigned char* at = sr + g_meshPatches[i].rva;
        unsigned char code[6] = { 0xE8, 0, 0, 0, 0, 0x90 };           // call stub; nop
        int rel = static_cast<int>(stubs + 16 * i - (at + 5));
        memcpy(code + 1, &rel, 4);
        DWORD old;
        if (!VirtualProtect(at, 6, PAGE_EXECUTE_READWRITE, &old)) return "could not unprotect the code";
        memcpy(at, code, 6);
        VirtualProtect(at, 6, old, &old);
        FlushInstructionCache(GetCurrentProcess(), at, 6);
        g_meshPatches[i].at = at;
    }
    g_meshStageOn = true;
    return nullptr;
}

static void RemoveMeshStage()
{
    for (CallPatch& c : g_meshPatches)
    {
        if (!c.at) continue;
        DWORD old;
        if (VirtualProtect(c.at, 6, PAGE_EXECUTE_READWRITE, &old))
        {
            memcpy(c.at, c.bytes, 6);
            VirtualProtect(c.at, 6, old, &old);
            FlushInstructionCache(GetCurrentProcess(), c.at, 6);
        }
        c.at = nullptr;
    }
    g_meshStageOn = false;
}

static void InstallMeshStageOnce()   // game thread, between frames
{
    static bool tried;
    if (tried || !OptionOn("model_staging")) return;
    tried = true;
    const char* why = InstallMeshStage();
    if (why) Log("staged model vertex fill: not installed (%s)", why);
    else Log("staged model vertex fill: on");
}

static void LogMeshStage()
{
    if (!g_meshStageOn) return;
    uint64_t staged = meshstage::g_staged.exchange(0), stock = meshstage::g_stock.exchange(0);
    uint64_t verts = meshstage::g_vertices.exchange(0), fill = meshstage::g_fillTicks.exchange(0), copy = meshstage::g_copyTicks.exchange(0);
    if (staged || stock)
        Log("model meshes (30 s): %llu staged (%llu vertices, fill %.1f ms, copy %.1f ms), %llu filled the stock way",
            staged, verts, fill / g_tscMs, copy / g_tscMs, stock);
    for (int r = 0; r < meshstage::RejCount; r++)
    {
        uint64_t n = meshstage::g_reject[r].exchange(0);
        if (n) Log("model meshes: %llu not staged: %s", n, meshstage::RejectName[r]);
        static bool printed[meshstage::RejCount];
        auto& s = meshstage::g_sample[r];
        if (printed[r] || !s.ready) continue;
        printed[r] = true;
        std::atomic_thread_fence(std::memory_order_acquire);
        char line[640]; int at = snprintf(line, sizeof line, "verts %d stride %d compression %d component %d; size/offset:", s.verts, s.stride, s.compression, s.component);
        for (int i = 0; i < meshstage::Components && at < static_cast<int>(sizeof line) - 24; i++)
            at += snprintf(line + at, sizeof line - at, " %d/%lld", s.sizes[i], s.offsets[i]);
        Log("model meshes: first '%s' descriptor: %s", meshstage::RejectName[r], line);
    }
}

// Render thread gates (qms.h): logged at start and whenever one of them changes.
static void LogQms()   // game thread
{
    auto ms = StockModule(L"materialsystem.dll");
    if (!ms && GetModuleHandleW(L"materialsystem.dll")) return;   // our own material system has no such gates
    static void* sys;
    if (ms && !sys)
        if (auto create = reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(reinterpret_cast<HMODULE>(ms), "CreateInterface")))
            sys = create("VMaterialSystem080", nullptr);
    qms::Gates g = qms::Read(ms, sys);
    static char last[512];
    char line[512];
    if (!g.ok)
        snprintf(line, sizeof line, "render thread gates: not read (interface %p, EndFrame slot %d, AllowThreading slot %d)", sys, g.endFrameSlot, g.allowSlot);
    else
        snprintf(line, sizeof line, "render thread gates: mode %d, ideal %d, allowed %d, device ready %d, forced single %d, unavailable %d, owned %d, deferred %d; %s %d; GMod switch %s %d (slots %d/%d)",
                 g.mode, g.ideal, g.allow, g.deviceReady, g.forcedSingle, g.unavailable, g.owned, g.deferred,
                 g.queueName ? g.queueName : "?", g.queueValue, g.gateName ? g.gateName : "?", g.gateValue, g.endFrameSlot, g.allowSlot);
    if (strcmp(line, last)) { Log("%s", line); strcpy_s(last, line); }
}

// Render thread (qms.h): the GMod switch in EndFrame no longer holds the queued mode at 0.
static unsigned char* g_qmsSite;   // materialsystem base while the select is rewritten
static bool g_poolGrown;           // the job pool has its workers (grown, or enough already)
// g_sa12On (the native D3D12 shader API serves the game) is declared with the telemetry above

static void InstallRenderThreadOnce()   // game thread, between frames
{
    static bool tried;
    if (tried || !OptionOn("render_thread")) return;
    tried = true;
    auto ms = StockModule(L"materialsystem.dll");
    const char* why = ms ? qms::CheckSite(ms) : WhyNoStock(L"materialsystem.dll", "our own materialsystem.dll is in use, the fix is for the game's own", "materialsystem.dll not loaded");
    if (!why && !qms::WriteSite(ms, qms::GateNew)) why = "could not unprotect the code";
    if (why) { Log("render thread: not installed (%s)", why); return; }
    g_qmsSite = ms;
    Log("render thread: on (EndFrame ignores the GMod switch; the engine's own fallbacks stay)");
    TelemetryFlags(telemetry::FlagRenderThread, true);
}

static void RemoveRenderThread()   // game thread
{
    if (!g_qmsSite) return;
    qms::WriteSite(g_qmsSite, qms::GateSelect);
    g_qmsSite = nullptr;
}

// Job pool workers (jobpool.h): grown once, on the game thread, while the pool is idle.
static bool g_poolFailed;   // switched on but the pool could not be grown
static void TryGrowPool()   // game thread
{
    static bool done;
    static ULONGLONG nextTry;
    static int busyTries;
    if (done) return;
    ULONGLONG now = GetTickCount64();
    if (now < nextTry) return;
    nextTry = now + 100;
    if (!OptionOn("worker_pool")) { done = true; return; }
    HMODULE vs = GetModuleHandleW(L"vstdlib.dll");
    auto pp = vs ? reinterpret_cast<void**>(GetProcAddress(vs, "g_pThreadPool")) : nullptr;
    jobpool::Pool pool;
    const char* why = jobpool::Resolve(reinterpret_cast<unsigned char*>(vs), pp ? *pp : nullptr, pool);
    if (why) { done = true; g_poolFailed = true; Log("job pool: not grown (%s)", why); return; }
    int cores = jobpool::Cores(), wanted = jobpool::Wanted(cores), before, after;
    switch (jobpool::Grow(pool, wanted, before, after))
    {
    case jobpool::Busy:
        if (++busyTries % 600 == 0) Log("job pool: still busy after %d tries; waiting for an idle moment", busyTries);
        return;
    case jobpool::Grown: Log("job pool: %d -> %d workers (%d cores)", before, after, cores); g_poolGrown = true; break;
    case jobpool::AlreadyEnough: Log("job pool: %d workers already (%d cores)", before, cores); g_poolGrown = true; break;
    case jobpool::Failed: g_poolFailed = true; Log("job pool: Start did not add workers (%d -> %d)", before, after); break;
    }
    done = true;
}

// Threaded bone setup (bones.h): the worker re-checks the Lua guard, no worker resolves a position that Lua has a function
// for, sets up an entity with Lua bones or calls a Lua bone callback during the pass, then the pass is switched on.
static unsigned char* g_bonesAt;   // client base while installed

static void InstallBonesOnce()   // game thread, between frames
{
    static bool tried;
    if (tried || !OptionOn("threaded_bones")) return;
    tried = true;
    auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    const char* why = cl ? bones::CheckSites(cl) : "client.dll not loaded";
    unsigned char* mem = why ? nullptr : AllocNear(cl, 64);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !bones::HookWorkerSite(cl, mem)) why = "could not unprotect the bone worker";
    if (!why && !bones::HookPositionSite(cl))
    {
        bones::Write(cl + bones::RvaWorker, bones::WorkerCode, 7);
        why = "could not patch the position resolution";
    }
    if (!why && !bones::HookSetupEntry(cl))
    {
        bones::UnhookPositionSite();
        bones::Write(cl + bones::RvaWorker, bones::WorkerCode, 7);
        why = "could not patch the entry of the bone setup";
    }
    if (!why && !bones::HookCallbackLoop(cl))
    {
        bones::UnhookSetupEntry();
        bones::UnhookPositionSite();
        bones::Write(cl + bones::RvaWorker, bones::WorkerCode, 7);
        why = "could not patch the loop of the Lua bone callbacks";
    }
    if (!why && !bones::Write(cl + bones::RvaFlagTest, bones::FlagNew, 2))
    {
        bones::UnhookCallbackLoop();
        bones::UnhookSetupEntry();
        bones::UnhookPositionSite();
        bones::Write(cl + bones::RvaWorker, bones::WorkerCode, 7);
        why = "could not unprotect the threaded bone switch";
    }
    if (why) { Log("threaded bones: not installed (%s)", why); return; }
    g_bonesAt = cl;
    const bool counted = OptionOn("session_recording") && bones::HookSetupCount(cl);
    Log("threaded bones: on (entities with Lua bone callbacks, bone manipulators, a model not ready or an unresolved position that Lua has a function for "
        "stay on the game thread; during the pass no worker resolves such a position or sets up such an entity on the way of another)%s",
        counted ? "; setups outside the pass are counted" : "");
}

static void RemoveBones()   // game thread, between frames: no threaded pass is running
{
    if (!g_bonesAt) return;
    if (const char* why = bones::UnhookSetupCount()) Log("threaded bones: the count of setups stays (%s)", why);
    static const unsigned char test[2] = { 0x85, 0xC0 };
    bones::Write(g_bonesAt + bones::RvaFlagTest, test, 2);
    if (const char* why = bones::UnhookCallbackLoop()) Log("threaded bones: the patch at the loop of the Lua bone callbacks stays (%s)", why);
    if (const char* why = bones::UnhookSetupEntry()) Log("threaded bones: the patch at the entry of the bone setup stays (%s)", why);
    if (const char* why = bones::UnhookPositionSite()) Log("threaded bones: the position patch stays (%s)", why);
    bones::Write(g_bonesAt + bones::RvaWorker, bones::WorkerCode, 7);
    g_bonesAt = nullptr;
}

// The scratch arrays of bone setup (engine/posebuffers.h): each thread keeps the ones it returned.
#include "engine/posebuffers.h"
static void InstallPoseBuffersOnce()   // game thread, between frames: no bone setup is running
{
    static bool tried;
    if (tried || !OptionOn("pose_buffers")) return;
    auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    if (!cl) return;   // client.dll comes with the first map: try again then
    tried = true;
    const char* why = posebuffers::Install(cl);
    if (why) Log("pose buffers: not installed (%s)", why);
    else Log("pose buffers: each thread keeps its scratch arrays for bone setup");
}

static void RemovePoseBuffers()   // game thread, between frames: no bone setup is running
{
    if (const char* why = posebuffers::Remove()) Log("pose buffers: a function was not restored (%s)", why);
}

static void LogBones()
{
    if (!g_bonesAt) return;
    const uint64_t workers = bones::g_threaded.exchange(0), left = bones::g_leftToGame.exchange(0);
    const uint64_t leftModel = bones::g_leftModel.exchange(0), leftLuaBones = bones::g_leftLuaBones.exchange(0), leftLuaPosition = bones::g_leftLuaPosition.exchange(0);
    const uint64_t byLuaBones = bones::g_outsideLuaBones.exchange(0), byFewBones = bones::g_outsideSmall.exchange(0), byParent = bones::g_outsideParent.exchange(0),
                   unprepared = bones::g_outsideOther.exchange(0);
    const uint64_t kept = bones::g_positionsKept.exchange(0), refused = bones::g_nestedRefused.exchange(0),
                   skipped = bones::g_callbacksSkipped.exchange(0);
    if (workers || left)
        Log("threaded bones (30 s): %llu set up on workers, %llu left to the game thread (%llu model not ready, %llu Lua bone callback or manipulator, "
            "%llu position with a Lua function); %llu positions kept for the game thread, %llu nested setups refused on workers, "
            "%llu Lua bone callbacks skipped on workers",
            workers, left, leftModel, leftLuaBones, leftLuaPosition, kept, refused, skipped);
    if (byLuaBones || byFewBones || byParent || unprepared)
        Log("threaded bones (30 s): %llu setups computed outside the pass: %llu move parent, %llu Lua bone callback or manipulator, %llu fewer than 16 bones, "
            "%llu not prepared (first seen, set up again or left by the worker)",
            byLuaBones + byFewBones + byParent + unprepared, byParent, byLuaBones, byFewBones, unprepared);
}

// IK lock check (ikguard.h): a model whose lock list no longer fits its files is animated without it.
static unsigned char* g_ikGuardAt;   // client base while installed

static void InstallIkGuardOnce()   // game thread, between frames: no bone setup is running
{
    static bool tried;
    if (tried || !OptionOn("ik_lock_check")) return;
    auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    if (!cl) return;   // client.dll comes with the first map: try again then
    tried = true;
    const char* why = ikguard::CheckSites(cl);
    unsigned char* mem = why ? nullptr : AllocNear(cl, 48);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !ikguard::HookSite(cl, mem)) why = "could not unprotect the function";
    if (why) { Log("IK lock check: not installed (%s)", why); return; }
    g_ikGuardAt = cl;
    Log("IK lock check: on (models whose IK locks do not fit their files are animated without them)");
}

static void RemoveIkGuard()   // game thread, between frames: no bone setup is running
{
    if (!g_ikGuardAt) return;
    ikguard::Unhook(g_ikGuardAt);
    g_ikGuardAt = nullptr;
}

static void LogIkGuard()
{
    if (!g_ikGuardAt) return;
    static bool named;
    if (!named && ikguard::g_named.load(std::memory_order_acquire) == 2)
    {
        named = true;
        Log("IK lock check: the IK locks of %s do not fit its animation files (one was probably replaced by an addon); the game would have crashed or read stray data", ikguard::g_name);
    }
    if (uint64_t n = ikguard::g_skipped.exchange(0)) Log("IK lock check (30 s): %llu bone setups without autoplay IK locks", n);
}

// Model refresh after an addon mount (modelrefresh.h): entities drop their model data only for a model the
// cache flushes, and only those that hold it.
static unsigned char* g_modelRefreshAt;   // engine base while installed

static void InstallModelRefreshOnce()   // game thread, between frames: no mount is running
{
    static bool tried;
    if (tried || !OptionOn("model_refresh")) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    const char* why = en ? modelrefresh::CheckSite(en) : "engine.dll not loaded";
    unsigned char* mem = why ? nullptr : AllocNear(en, 16);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !modelrefresh::HookSite(en, mem)) why = "could not unprotect the model refresh";
    if (why) { Log("model refresh: not rewritten (%s)", why); return; }
    g_modelRefreshAt = en;
    Log("model refresh: rewritten (an addon mount drops the model data only of entities that use a model it reloads)");
}

static void RemoveModelRefresh()   // game thread, between frames
{
    if (!g_modelRefreshAt) return;
    if (const char* why = modelrefresh::Unhook(g_modelRefreshAt)) Log("model refresh: left in place (%s)", why);
    g_modelRefreshAt = nullptr;
}

static void LogModelRefresh()
{
    if (!g_modelRefreshAt) return;
    using namespace modelrefresh;
    static uint64_t refreshed, errors, visited, dropped, own;
    const uint64_t r = g_refreshed.load(), e = g_errorModels.load(), v = g_visited.load(), d = g_dropped.load(), o = g_ownWalks.load();
    if (r != refreshed)
        Log("model refresh (30 s): %llu models after addon mounts, %llu of them reloaded (error models); %llu of %llu animating entities dropped their model data%s",
            r - refreshed, e - errors, d - dropped, v - visited, o != own ? " (some walks were the game's own: unknown client or server build)" : "");
    refreshed = r; errors = e; visited = v; dropped = d; own = o;
}

// Render distance (farview.h, gfx_view_distance): the far plane moved out to the distance chosen, no static prop or entity fade by
// distance. Step 0 is stock and leaves client.dll as it is; the video options change the step while the game runs (gameui_video.h).
static unsigned char* g_farViewAt;   // client base while written
static unsigned g_farViewParts;
static bool g_farViewRefused;        // the build is not the known one: not tried again
static int g_farViewStep = -1;       // the step asked for; -1 until the options file was read
static bool OptionOn(const char* key);
static const std::unordered_map<std::string, char>* OptionsRead();

// Tells the replacement studiorender that the far plane is moved out, so its far-prop LODs and skips apply (sr_main.cpp).
static void SetFarViewState(bool installed)
{
    const G64Core* core = g_core.load(std::memory_order_acquire);
    if (core && core->size >= offsetof(G64Core, SetPatchState) + sizeof core->SetPatchState) core->SetPatchState(G64_PATCH_FAR_VIEW, installed);
}
static void RemoveFarView();
static bool InstallFarView()
{
    if (g_farViewAt) return true;
    if (g_farViewRefused) return false;
    auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    if (!cl) return false;   // client.dll comes with the first map: tried again then
    if (const char* why = farview::CheckClient(cl)) { g_farViewRefused = true; Log("render distance: not installed (%s)", why); return false; }
    unsigned parts = farview::AllParts;
    auto en = reinterpret_cast<const unsigned char*>(GetModuleHandleW(L"engine.dll"));
    if (const char* why = en ? farview::CheckEngine(en) : "engine.dll not loaded")
    {
        parts &= ~farview::StaticPropFade;
        Log("render distance: static props keep their fade (%s)", why);
    }
    g_farViewAt = cl;
    g_farViewParts = parts;
    if (!farview::Apply(cl, parts))
    {
        farview::Remove(cl, parts);
        g_farViewAt = nullptr;
        g_farViewRefused = true;
        Log("render distance: not installed (could not unprotect client.dll's code)");
        return false;
    }
    SetFarViewState(true);
    return true;
}
// Game thread: from one of its Lua calls, also the one a view's setup makes (farview.h, OverrideViewCall), or from the video options.
static void SetViewDistance(int step)
{
    step = (std::clamp)(step, 0, farview::StepCount - 1);
    const bool changed = step != g_farViewStep;
    g_farViewStep = step;
    farview::g_farZ.store(farview::Steps[step].units);
    if (step == 0) { RemoveFarView(); if (changed) Log("render distance: map default"); return; }
    if (InstallFarView() && changed)
        Log("render distance: %s (far plane at least %.0f units%s, entities without distance fade)", farview::Steps[step].name, farview::Steps[step].units,
            (g_farViewParts & farview::StaticPropFade) ? ", static props without distance fade" : "");
}
static void InstallFarViewOnce()   // game thread
{
    if (g_farViewStep < 0)
    {
        int step = 0;
        if (auto* m = SafeMode() ? nullptr : OptionsRead())
        {
            auto it = m->find("gfx_view_distance");
            if (it != m->end() && it->second >= '0' && it->second <= '9') step = it->second - '0';
            else if (OptionOn("gfx_unlimited_distance")) step = farview::StepCount - 1;   // the older on/off switch
        }
        SetViewDistance(step);
    }
    else if (g_farViewStep > 0) SetViewDistance(g_farViewStep);   // client.dll may have come since
}

static void RemoveFarView()   // game thread
{
    if (!g_farViewAt) return;
    SetFarViewState(false);
    farview::Remove(g_farViewAt, g_farViewParts);
    g_farViewAt = nullptr;
}

// Shadow drawing counters (shadowstat.h): calls, queued decals and time of RenderShadows.
static unsigned char* g_shadowAt;   // engine base while installed
static bool OptionOn(const char* key);

static void InstallShadowStatOnce()   // game thread, between frames
{
    static bool tried;
    if (tried || !OptionOn("shadow_stats")) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    const char* why = en ? shadowstat::CheckSite(en) : "engine.dll not loaded";
    unsigned char* mem = why ? nullptr : AllocNear(en, 64);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !shadowstat::HookSite(en, mem)) why = "could not unprotect RenderShadows";
    if (why) { Log("shadow counters: not installed (%s)", why); return; }
    g_shadowAt = en;
}

static void RemoveShadowStat()   // game thread, between frames
{
    if (!g_shadowAt) return;
    shadowstat::Unhook(g_shadowAt);
    g_shadowAt = nullptr;
}

// Displacement shadow vertices (dispshadow.h): the per-decal step rewritten, same bytes out.
static unsigned char* g_dispShadowAt;   // engine base while installed
static bool g_dispShadowCacheOn;        // the fragment allocation is hooked and the vertex cache in use

static void InstallDispShadowOnce()   // game thread, between frames: no shadow list is being built
{
    static bool tried;
    if (tried || !OptionOn("disp_shadows")) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    const char* why = en ? dispshadow::CheckSite(en) : "engine.dll not loaded";
    unsigned char* mem = why ? nullptr : AllocNear(en, 16);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !dispshadow::HookSite(en, mem)) why = "could not unprotect the displacement shadow step";
    if (why) { Log("displacement shadows: not rewritten (%s)", why); return; }
    g_dispShadowAt = en;
    Log("displacement shadows: vertex step rewritten (same output, builder kept in registers)");

    why = dispshadow::CheckCacheSite(en);
    mem = why ? nullptr : AllocNear(en, dispshadow::CacheStubSize);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !dispshadow::HookCache(en, mem)) why = "could not unprotect the shadow fragment allocation";
    if (why) { Log("displacement shadows: vertices not cached (%s)", why); return; }
    g_dispShadowCacheOn = true;
    Log("displacement shadows: finished vertices kept per decal until its fragments or shadow change");

    if (!OptionOn("disp_shadows_kept")) return;
    const HMODULE renderer = GetModuleHandleW(L"g64render.dll");
    const auto kept = renderer ? reinterpret_cast<g64ms::KeptVerticesFn>(GetProcAddress(renderer, g64ms::kKeptVerticesExport)) : nullptr;
    dispshadow::g_keptApi = kept ? kept() : nullptr;
    Log("displacement shadows: %s", dispshadow::g_keptApi ? "the mesh refers to the kept vertices, the render thread copies them" : "vertices copied into the mesh (the game's own material system draws)");
}

// Glyph lookups (glyphlookup.h): cached character widths and glyphs answered without the stock per-character tree searches.
static unsigned char* g_glyphLookupAt;   // vguimatsurface base while installed

static void InstallGlyphLookupOnce()   // game thread, between frames: no text is being drawn
{
    static bool tried;
    if (tried || !OptionOn("vgui_glyph_lookup")) return;
    tried = true;
    auto surface = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"vguimatsurface.dll"));
    const char* why = surface ? glyphlookup::CheckSite(surface) : "vguimatsurface.dll not loaded";
    unsigned char* mem = why ? nullptr : AllocNear(surface, 64);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !glyphlookup::HookSite(surface, mem)) why = "could not unprotect the glyph lookup entries";
    if (why) { Log("glyph lookups: not rewritten (%s)", why); return; }
    g_glyphLookupAt = surface;
    Log("glyph lookups: cached character widths and glyphs answered inline (same trees, same results)");
}

static void RemoveGlyphLookup()
{
    if (!g_glyphLookupAt) return;
    if (const char* why = glyphlookup::Unhook(g_glyphLookupAt)) Log("glyph lookups: not all restored (%s)", why);
    g_glyphLookupAt = nullptr;
}

// Whole strings (textdraw.h): text is drawn in fewer draws and measured in one pass, on top of the glyph lookups.
static bool g_textDrawOn;

static void InstallTextDrawOnce()   // game thread, between frames, after the glyph lookups
{
    static bool tried;
    if (tried || !OptionOn("vgui_text_draw")) return;
    tried = true;
    const char* why = g_glyphLookupAt ? textdraw::CheckSite(g_glyphLookupAt) : "vgui_glyph_lookup is off or not installed";
    unsigned char* stubs = why ? nullptr : AllocNear(g_glyphLookupAt, textdraw::StubBytes);
    if (!why && !stubs) why = "no memory near the module";
    if (!why && !textdraw::HookSite(g_glyphLookupAt, stubs)) why = "could not unprotect the text functions";
    if (why) { Log("text drawing: not rewritten (%s)", why); return; }
    g_textDrawOn = true;
    Log("text drawing: the characters of a string are drawn by texture page, text sizes are added up in one pass");
}

static void RemoveTextDraw()
{
    if (!g_textDrawOn) return;
    if (const char* why = textdraw::Unhook()) Log("text drawing: not all restored (%s)", why);
    g_textDrawOn = false;
}

static void LogTextDraw()
{
    static uint64_t logged;
    const textdraw::Report& report = textdraw::g_report;
    if (!g_textDrawOn || report.strings == logged) return;
    logged = report.strings;
    Log("text drawing: %llu strings in %llu draws instead of %llu; %llu strings left to the game's function", static_cast<unsigned long long>(report.strings),
        static_cast<unsigned long long>(report.draws), static_cast<unsigned long long>(report.shippedDraws), static_cast<unsigned long long>(report.shipped));
}

// Font cache (fontcache.h): characters Windows drew once are not drawn again after surface.CreateFont emptied the glyph cache.
static bool g_fontCacheOn;
static bool g_fontAheadOn;   // fonts of faces without hinting programs are drawn ahead (vgui_font_ahead)

static void InstallFontCacheOnce()   // game thread, between frames: no text is being drawn
{
    static bool tried;
    if (tried || !OptionOn("vgui_font_cache")) return;
    tried = true;
    const auto surface = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"vguimatsurface.dll"));
    const auto vgui = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"vgui2.dll"));
    const char* why = surface && vgui ? fontcache::CheckSite(surface, vgui) : "vguimatsurface.dll or vgui2.dll not loaded";
    // A draw-ahead site that is not as expected costs only the drawing ahead, not the kept pixels.
    const char* aheadWhy = !why && OptionOn("vgui_font_ahead") ? fontcache::CheckAheadSite(surface) : nullptr;
    const bool ahead = !why && OptionOn("vgui_font_ahead") && !aheadWhy;
    if (!why) why = fontcache::Hook(surface, vgui, ahead);
    if (why) { Log("font cache: not installed (%s)", why); return; }
    g_fontCacheOn = true;
    g_fontAheadOn = ahead;
    Log("font cache: the pixels of drawn characters are kept when surface.CreateFont empties the glyph cache");
    if (aheadWhy) Log("font cache: fonts are not drawn ahead (%s)", aheadWhy);
    if (ahead) Log("font cache: fonts of faces without hinting programs are drawn ahead on another thread");
}

static void RemoveFontCache()
{
    if (!g_fontCacheOn) return;
    if (const char* why = fontcache::Unhook()) Log("font cache: not all restored (%s)", why);
    g_fontCacheOn = g_fontAheadOn = false;
}

static void LogFontCache()
{
    if (!g_fontCacheOn) return;
    Log("font cache: %llu characters drawn by Windows, %llu answered with kept pixels, %.1f MB kept", static_cast<unsigned long long>(fontcache::g_report.drawn.load()),
        static_cast<unsigned long long>(fontcache::g_report.repeated.load()), static_cast<double>(fontcache::g_report.bytes.load()) / (1024.0 * 1024.0));
}

// Every second call, which is once a minute, and only when characters were drawn ahead or taken since the last line.
static void LogFontAhead()
{
    static bool skip;
    static unsigned long long loggedAhead, loggedTaken;
    if (!g_fontAheadOn) return;
    skip = !skip;
    if (skip) return;
    const fontcache::Report& report = fontcache::g_report;
    const unsigned long long ahead = report.ahead.load(), taken = report.taken.load();
    if (ahead == loggedAhead && taken == loggedTaken) return;
    loggedAhead = ahead;
    loggedTaken = taken;
    Log("fonts drawn ahead: %llu characters drawn ahead, %llu of them taken by the game thread, %llu drawn by the game thread itself; %llu fonts drawn ahead, %llu of hinted faces left, %.1f MB waiting",
        ahead, taken, static_cast<unsigned long long>(report.drawn.load()), static_cast<unsigned long long>(report.fontsAhead.load()),
        static_cast<unsigned long long>(report.fontsLeft.load()), static_cast<double>(report.aheadBytes.load()) / (1024.0 * 1024.0));
}

// Option spawn_menu=1. Panel depths (panelorder.h): a panel is found among its siblings without a virtual call for each.
static unsigned char* g_panelOrderAt;   // vgui2 base while installed

static void InstallPanelOrderOnce()   // game thread, between frames: no panel is being moved
{
    static bool tried;
    if (tried || !OptionOn("spawn_menu")) return;
    tried = true;
    auto vgui2 = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"vgui2.dll"));
    const char* why = vgui2 ? panelorder::CheckSite(vgui2) : "vgui2.dll not loaded";
    if (!why && !panelorder::Hook(vgui2)) why = "could not unprotect the panel vtable";
    if (why) { Log("panel order: not rewritten (%s)", why); return; }
    g_panelOrderAt = vgui2;
    Log("panel order: a panel's place among its siblings is searched from the end, inline (same order)");
}

static void RemovePanelOrder()
{
    if (!g_panelOrderAt) return;
    if (const char* why = panelorder::Unhook(g_panelOrderAt)) Log("panel order: not restored (%s)", why);
    g_panelOrderAt = nullptr;
}

// Option spawn_menu=1. Model icons (spawnicons.h): their pictures load within a time per frame, their files are read ahead.
static unsigned char* g_spawnIconsAt;   // client base while installed
static unsigned char* g_spawnIconsStub;

static void InstallSpawnIconsOnce()   // game thread, between frames: no panel is being painted
{
    static bool tried;
    if (tried || !OptionOn("spawn_menu")) return;
    auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    if (!cl) return;   // client.dll comes with the first map: try again then
    tried = true;
    const char* why = spawnicons::CheckSite(cl);
    wchar_t path[MAX_PATH] = L"";
    if (!why && !GetModuleFileNameW(reinterpret_cast<HMODULE>(cl), path, MAX_PATH)) why = "the game's folder is not known";
    for (int up = 0; !why && up < 3; up++)   // from garrysmod\bin\win64\client.dll to garrysmod
    {
        wchar_t* const slash = wcsrchr(path, L'\\');
        if (slash) *slash = 0;
        else why = "the game's folder is not known";
    }
    unsigned char* stub = why ? nullptr : AllocNear(cl, spawnicons::StubSize);
    if (!why && !stub) why = "no memory near the module";
    if (!why && !spawnicons::Hook(cl, stub, std::wstring(path) + L"\\materials\\")) why = "no reader threads, or could not unprotect the paint";
    if (why) { Log("spawn icons: load as in the game (%s)", why); return; }
    g_spawnIconsAt = cl;
    g_spawnIconsStub = stub;
    Log("spawn icons: pictures load for up to %.0f ms per frame, files of waiting ones are read on %lu threads",
        spawnicons::FrameBudgetMs, spawnicons::ReaderThreads);
}

static void RemoveSpawnIcons()
{
    if (!g_spawnIconsAt) return;
    if (const char* why = spawnicons::Unhook(g_spawnIconsAt, g_spawnIconsStub)) Log("spawn icons: not restored (%s)", why);
    g_spawnIconsAt = nullptr;
}

static void LogSpawnMenu()
{
    if (g_spawnIconsAt)
    {
        spawnicons::Report& r = spawnicons::g_report;
        const uint64_t loaded = r.loaded.exchange(0), putOff = r.putOff.exchange(0), frames = r.framesWithLoads.exchange(0);
        const double perMs = spawnicons::TicksPerMs();
        const double loadMs = static_cast<double>(r.loadTicks.exchange(0)) / perMs, worstMs = static_cast<double>(r.worstFrameTicks.exchange(0)) / perMs;
        const uint64_t filesRead = spawnicons::g_files->filesRead.exchange(0);
        const double readMs = static_cast<double>(spawnicons::g_files->readTicks.exchange(0)) / perMs;
        if (loaded || putOff)
            Log("spawn icons (30 s): %llu loaded in %.1f ms over %llu frames (worst frame %.1f ms), put off %llu times; %llu files read ahead in %.1f ms of the readers",
                loaded, loadMs, frames, worstMs, putOff, filesRead, readMs);
    }
    if (g_panelOrderAt)
    {
        const uint64_t calls = panelorder::g_calls.exchange(0), passedOver = panelorder::g_passedOver.exchange(0);
        if (passedOver >= 100000) Log("panel order (30 s): %llu depths set, %llu siblings the game's search would have asked for", calls, passedOver);
    }
}

// Option workshop_progress=1. The progress of a Workshop download (steamprogress.h): the game thread no longer waits for Steam's answer.
static unsigned char* g_steamProgressAt;   // client base while installed
static unsigned char* g_steamProgressStub;

static void InstallSteamProgressOnce()   // game thread: Steam's pipes are made here only
{
    static bool tried;
    if (tried || !OptionOn("workshop_progress")) return;
    auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    if (!cl || !en) return;   // client.dll comes with the first map: try again then
    steamprogress::SteamApi api{};
    const char* why = steamprogress::BindSteamApi(api);
    if (!why && !api.gamePipe()) return;   // the game has not started Steam yet
    tried = true;
    if (!why) why = steamprogress::CheckSite(cl, en, api.shutdown);
    unsigned char* stub = why ? nullptr : AllocNear(cl, steamprogress::StubSize);
    if (!why && !stub) why = "no memory near the module";
    if (!why) why = steamprogress::Hook(cl, en, stub, api);
    if (why) { Log("workshop progress: asked for on the game thread, as in the game (%s)", why); return; }
    g_steamProgressAt = cl;
    g_steamProgressStub = stub;
    Log("workshop progress: a download's progress is asked for on a thread of its own, every %lu ms", steamprogress::PollMs);
    Log("workshop files: the files of installed addons are read ahead when a script asks for them");
}

static void RemoveSteamProgress()
{
    if (!g_steamProgressAt) return;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    if (const char* why = steamprogress::Unhook(g_steamProgressAt, en, g_steamProgressStub)) Log("workshop progress: not all restored (%s)", why);
    g_steamProgressAt = nullptr;
}

static void LogSteamProgress()   // any thread: reads counters only
{
    if (!g_steamProgressAt) return;
    steamprogress::Report& r = steamprogress::g_report;
    const uint64_t asked = r.asked.exchange(0), polls = r.polls.exchange(0), longestMs = r.longestPollMs.exchange(0);
    if (asked) Log("workshop progress (30 s): shown in %llu frames, Steam asked %llu times, longest answer %llu ms", asked, polls, longestMs);
    const uint64_t items = r.itemsQueued.exchange(0), files = r.filesRead.exchange(0), bytes = r.bytesRead.exchange(0);
    if (items) Log("workshop files (30 s): %llu addons asked for, %llu files read ahead, %.1f MB", items, files, bytes / 1048576.0);
}

// The spatial partition (voxelbits.h): boxes and rays pass over empty cells without searching for each.
static bool g_voxelBitsOn;

static void InstallVoxelBitsOnce()   // game thread, between frames
{
    static bool tried;
    static unsigned char* mem;
    if (tried || !OptionOn("voxel_bitmap")) return;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    const char* why = en ? voxelbits::Check(en) : "engine.dll not loaded";
    if (!why && !mem) mem = AllocNear(en, voxelbits::StubSize);
    if (!why && !mem) why = "no memory near the module";
    if (!why) why = voxelbits::Hook(en, mem);
    if (why == voxelbits::Busy) return;   // called from inside a query: the next call installs it
    tried = true;
    if (why) { Log("spatial partition: not rewritten (%s)", why); return; }
    g_voxelBitsOn = true;
    Log("spatial partition: a bitmap of the occupied cells, boxes and rays skip the empty ones");
}

static void RemoveVoxelBits()   // game thread, between frames
{
    if (!g_voxelBitsOn) return;
    const char* why = voxelbits::Unhook();
    if (why) Log("spatial partition: not removed (%s)", why);
    g_voxelBitsOn = why == voxelbits::Busy;
}

// The translucency of an entity (translucency.h): its materials' proxies run without a bind of each material.
static unsigned char* g_translucencyAt;   // engine base while installed

static void InstallTranslucencyOnce()   // game thread, between frames: no entity is being asked
{
    static bool tried;
    if (tried || !OptionOn("translucency_proxies")) return;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    void* materials = nullptr;
    if (en) memcpy(&materials, en + translucency::MaterialSystem, sizeof materials);
    if (en && !materials) return;   // not connected yet
    tried = true;
    const char* why = en ? translucency::Check(en) : "engine.dll not loaded";
    const translucency::RunProxiesFn run = why ? nullptr : translucency::ProxiesOf(materials);
    if (!why && !run) why = "the game runs with its own materialsystem.dll";
    unsigned char* mem = why ? nullptr : AllocNear(en, enginepatch::AbsoluteJumpSize);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !translucency::Hook(en, mem, run)) why = "could not unprotect Mod_RecomputeTranslucency";
    if (why) { Log("translucency: not rewritten (%s)", why); return; }
    g_translucencyAt = en;
    Log("translucency: an entity's material proxies run without binding the materials");
}

static void RemoveTranslucency()
{
    if (!g_translucencyAt) return;
    if (const char* why = translucency::Unhook(g_translucencyAt)) Log("translucency: not removed (%s)", why);
    g_translucencyAt = nullptr;
}

static unsigned char* g_lightCacheAt;   // engine base while installed

static void InstallLightCacheOnce()   // game thread, between frames: no light cache entry is being built
{
    static bool tried;
    if (tried || !OptionOn("light_cache")) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    const char* why = en ? lightcache::CheckSite(en) : "engine.dll not loaded";
    unsigned char* mem = why ? nullptr : AllocNear(en, 48);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !lightcache::HookSite(en, mem)) why = "could not unprotect the light cache function";
    if (why) { Log("light cache: not rewritten (%s)", why); return; }
    g_lightCacheAt = en;
    Log("light cache: static lighting rewritten (lights the entry cannot see are skipped inline, same calls for the rest)");
}

// Work the client repeats for every update packet and every entity in it (engine/packets.h, deltamerge.h, interptime.h, weaponfields.h).
static void InstallPacketsOnce()   // game thread, between frames: no packet is being read
{
    static bool copiesTried, mergeTried, baselineAheadTried, readAheadTried, referencesTried, limitsTried, interpTried, fieldsTried;
    if (!copiesTried && OptionOn("packet_baseline_blocks"))
    {
        copiesTried = true;
        auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
        const char* why = en ? packets::InstallCopy(en) : "engine.dll not loaded";
        if (why) Log("packets: entity baseline copies not rewritten (%s)", why);
        else Log("packets: entity baseline copies keep a block that has the right size");
    }
    if (!mergeTried && OptionOn("packet_delta_merge"))
    {
        mergeTried = true;
        auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
        const char* why = en ? deltamerge::Install(en) : "engine.dll not loaded";
        if (why) Log("packets: merges of baselines and changes not rewritten (%s)", why);
        else Log("packets: baselines and changes are merged in runs of properties");
    }
    const G64Core* const core = g_core.load(std::memory_order_acquire);
    if (!baselineAheadTried && core && OptionOn("packet_baseline_ahead"))
    {
        baselineAheadTried = true;
        auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
        const char* why = en ? baselinecopy::Install(en, core) : "engine.dll not loaded";
        if (why) Log("packets: the copy of all baselines stays on the game thread (%s)", why);
        else Log("packets: all baselines are copied by workers while the packet is read");
    }
    if (!readAheadTried && core && OptionOn("packet_read_ahead"))
    {
        readAheadTried = true;
        auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
        const char* why = en ? packetreader::Install(en, core) : "engine.dll not loaded";
        if (why) Log("packets: entities are not read ahead (%s)", why);
        else Log("packets: entities that enter the view are read ahead by a worker");
    }
    if (!referencesTried && OptionOn("packet_saved_references"))
    {
        auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
        if (!cl) return;   // client.dll comes with the first map: try again then
        referencesTried = true;
        const char* why = savedreferences::Install(cl);
        if (why) Log("packets: saved Lua references not rewritten (%s)", why);
        else Log("packets: saved Lua references are found by entity");
    }
    if (!limitsTried && OptionOn("packet_ammo_limits"))
    {
        auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
        if (!cl) return;   // client.dll comes with the first map: try again then
        limitsTried = true;
        const char* why = packets::InstallCarry(cl);
        if (why) Log("packets: ammunition limits not rewritten (%s)", why);
        else Log("packets: ammunition limits read gmod_maxammo once per question");
    }
    if (!interpTried && OptionOn("packet_interp_time"))
    {
        auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
        if (!cl) return;
        interpTried = true;
        const char* why = interptime::Install(cl);
        if (why) Log("packets: interpolation time not rewritten (%s)", why);
        else Log("packets: the interpolation time is worked out without the CRT's number parser");
    }
    if (!fieldsTried && OptionOn("packet_weapon_fields"))   // before InstallLuaCallsOnce: it replaces functions checked here
    {
        auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
        HMODULE lua = GetModuleHandleW(L"lua_shared.dll");
        if (!cl || !lua) return;
        fieldsTried = true;
        const char* why = weaponfields::Install(cl, lua);
        if (why) Log("packets: fields of scripted weapons not rewritten (%s)", why);
        else Log("packets: fields of scripted weapons are read in one go");
    }
}

static void RemovePackets()
{
    for (enginepatch::Replacement* patch : { &packets::g_copyPatch, &packets::g_carryPatch })
        if (const char* why = patch->Remove()) Log("packets: a function was not restored (%s)", why);
    for (const char* why : { packetreader::Remove(), baselinecopy::Remove(), deltamerge::g_patch.Remove(), interptime::Remove(), weaponfields::Remove(), savedreferences::Remove() })
        if (why) Log("packets: a function was not restored (%s)", why);
}

// SQLite of the client asks whether a journal exists without opening it (engine/sqlfiles.h).
static void InstallSqlFilesOnce()   // game thread
{
    static bool tried;
    const auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    if (tried || !cl || !OptionOn("sql_file_checks")) return;
    tried = true;
    if (const char* why = sqlfiles::Install(cl)) Log("sql files: checks for journals not changed (%s)", why);
    else Log("sql files: checks for journals no longer open the file");
}

static void RemoveSqlFiles()
{
    if (const char* why = sqlfiles::Remove()) Log("sql files: not restored (%s)", why);
}

static void LogSqlFiles()   // any thread: reads counters only
{
    const uint64_t asked = sqlfiles::g_asked.exchange(0), missing = sqlfiles::g_missing.exchange(0);
    if (asked) Log("sql files (30 s): %llu checks, %llu of them for files that do not exist", asked, missing);
}

// Walks of the client over its entities each frame: the values recorded for interpolation (engine/varhistory.h), the search of
// each player for one near it (engine/nearestplayer.h), the search for entities that think (engine/thinkwalk.h) and what their
// animation looks up (engine/sequencerate.h, engine/posenames.h); and prediction's copies (engine/predictioncopy.h).
static void InstallEntityWalksOnce()   // game thread, between frames: no entity is being updated
{
    static bool tried;
    const auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    if (tried || !cl) return;
    tried = true;
    if (OptionOn("client_value_history"))
    {
        if (const char* why = varhistory::Install(cl)) Log("entity walks: recording of values for interpolation not rewritten (%s)", why);
        else Log("entity walks: values for interpolation are recorded with the next entities' memory fetched ahead");
    }
    if (OptionOn("client_nearest_player"))
    {
        if (const char* why = nearestplayer::Install(cl)) Log("entity walks: search for the nearest player not rewritten (%s)", why);
        else Log("entity walks: players find the one near them without virtual calls");
    }
    if (OptionOn("client_entity_lookups"))
    {
        if (const char* why = thinkwalk::Install(cl)) Log("entity walks: search for entities that think not changed (%s)", why);
        else Log("entity walks: entities that think are fetched ahead");
        if (const char* why = sequencerate::Install(cl)) Log("entity walks: rate of a sequence not rewritten (%s)", why);
        else Log("entity walks: the rate of a sequence looks up only the animations that count");
        if (const char* why = posenames::Install(cl)) Log("entity walks: search for pose parameters not rewritten (%s)", why);
        else Log("entity walks: pose parameters are remembered by name");
    }
    if (OptionOn("client_prediction_copy"))
    {
        if (const char* why = predictioncopy::Install(cl)) Log("entity walks: prediction's copies not rewritten (%s)", why);
        else Log("entity walks: prediction copies fields by a prepared list");
    }
}

static void RemoveEntityWalks()
{
    if (predictioncopy::g_patch.Installed()) Log("entity walks: prediction used %zu prepared lists", predictioncopy::g_lists.size());
    for (const char* why : { varhistory::Remove(), nearestplayer::g_patch.Remove(), thinkwalk::g_patch.Remove(), sequencerate::g_patch.Remove(),
                             posenames::g_patch.Remove(), predictioncopy::Remove() })
        if (why) Log("entity walks: a function was not restored (%s)", why);
}

// World and decal batches (fullbatches.h): a full batch list is drawn and continued instead of the rest being left out.
static unsigned char* g_fullBatchesAt;   // engine base while installed

static void InstallFullBatchesOnce()   // game thread, between frames: no world or decal pass is running
{
    static bool tried;
    if (tried || !OptionOn("full_batches")) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    const char* why = en ? fullbatches::Check(en) : "engine.dll not loaded";
    if (!why && !fullbatches::Apply(en)) why = "could not unprotect the batch loops";
    if (why) { Log("full batches: not installed (%s)", why); return; }
    g_fullBatchesAt = en;
    Log("full batches: world and decal lists that fill up are drawn and continued, nothing is left out");
}

static void RemoveFullBatches()
{
    if (!g_fullBatchesAt) return;
    fullbatches::Remove(g_fullBatchesAt);
    g_fullBatchesAt = nullptr;
}

// The static prop loop (propdraw.h). It draws through our studiorender.dll, so it is left alone when the game runs with its own.
static unsigned char* g_propDrawAt;   // engine base while installed

static void InstallPropDrawOnce()   // game thread, between frames: no prop is being drawn
{
    static bool tried;
    if (tried || !OptionOn("prop_pass")) return;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    void* studio = nullptr;
    if (en) memcpy(&studio, en + propdraw::RvaStudioRender, sizeof studio);
    if (en && !studio) return;   // the renderer is not connected yet
    tried = true;
    const char* why = en ? propdraw::Check(en) : "engine.dll not loaded";
    sr::PropPass* pass = nullptr;
    if (!why)
    {
        HMODULE renderer = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, *static_cast<LPCWSTR*>(studio), &renderer);
        const auto get = renderer ? reinterpret_cast<sr::GetPropPassFn>(reinterpret_cast<void*>(GetProcAddress(renderer, sr::kGetPropPassExport))) : nullptr;
        pass = get ? get() : nullptr;
        if (!pass || pass->studioRender() != studio) why = "the game draws models with its own studiorender.dll";
    }
    unsigned char* mem = why ? nullptr : AllocNear(en, propdraw::StubSize);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !propdraw::Hook(en, mem, pass)) why = "could not unprotect the prop loop";
    if (why) { Log("static props: loop not rewritten (%s)", why); return; }
    g_propDrawAt = en;
    Log("static props: loop rewritten (hidden props dropped first, each model and light looked up once)");
}

static void RemovePropDraw()
{
    if (!g_propDrawAt) return;
    propdraw::Unhook(g_propDrawAt);
    g_propDrawAt = nullptr;
}

static void ReportPropDraw()   // game thread
{
    constexpr uint64_t ReportMs = 10000;
    static uint64_t next;
    const uint64_t now = GetTickCount64();
    if (!g_propDrawAt || now < next) return;
    const propdraw::Counts c = propdraw::g_counts;
    propdraw::g_counts = {};
    if (next && c.props)
        Log("static props in the last 10 s: %llu passes, %llu props, %llu hidden, %llu lit on top; %llu left to the engine (%llu decals, %llu projected textures, "
            "%llu baked lighting, %llu no light cache, %llu proxies or colours)", c.passes, c.props, c.hidden, c.lit, c.toEngine, c.decals, c.shadows, c.colors, c.lightCache, c.traced);
    next = now + ReportMs;
}

static unsigned char* g_lightStylesAt;   // engine base while installed

static void InstallLightStylesOnce()   // game thread, between frames: no light cache lookup is running
{
    static bool tried;
    if (tried || !OptionOn("light_styles")) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    const char* why = en ? lightstyles::CheckSite(en) : "engine.dll not loaded";
    unsigned char* mem = why ? nullptr : AllocNear(en, 56);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !lightstyles::HookSite(en, mem)) why = "could not unprotect the light cache lookup";
    if (why) { Log("light styles: not rewritten (%s)", why); return; }
    g_lightStylesAt = en;
    Log("light styles: lightstyle walk of the light cache lookup rewritten (only lights with a style are visited, same calls)");
}

static void RemoveLightStyles()
{
    if (!g_lightStylesAt) return;
    lightstyles::Unhook(g_lightStylesAt);
    g_lightStylesAt = nullptr;
}

// The surfaces of the world each dynamic light reaches (engine/lightmarks.h), marked before every view.
static void InstallLightMarksOnce()   // game thread, between frames: no light is being marked and no map loaded
{
    static bool tried;
    if (tried || !OptionOn("light_marks")) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    if (const char* why = en ? lightmarks::Install(en) : "engine.dll not loaded") Log("light marks: not rewritten (%s)", why);
    else Log("light marks: dynamic lights find the surfaces they reach in a copy of the map made for it (the first %u walks over a new copy and then 1 in %u are compared with the engine's)",
             lightmarks::FirstChecks, lightmarks::CheckInterval);
}

static void RemoveLightMarks()
{
    if (const char* why = lightmarks::Remove()) Log("light marks: not all restored (%s)", why);
}

static void LogLightMarks()
{
    if (!lightmarks::g_walkPatch.Installed()) return;
    if (lightmarks::g_differs) { Log("light marks: the engine's walk is used, as the copy of the map did not match it"); return; }
    if (lightmarks::g_refused) { Log("light marks: the engine's walk is used on this map (%s)", lightmarks::g_refused); return; }
    const lightmarks::Report r = lightmarks::g_report;
    lightmarks::g_report = {};
    if (r.walks == r.checked) return;
    Log("light marks: %llu walks, %.0f%% of them for a light that has not changed since its last, %.1f us and %.0f surfaces each; %llu compared with the engine's, no difference",
        r.walks, 100.0 * r.standing / r.walks, r.ticks / g_tscMs * 1000.0 / (r.walks - r.checked), double(r.marked) / r.walks, r.checked);
}

// The lightmap blocks of dynamic lights and changing light styles (engine/lightblocks.h).
static void InstallLightBlocksOnce()   // game thread, between frames: no block is being made
{
    static bool tried;
    if (tried || !OptionOn("light_blocks")) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    if (const char* why = en ? lightblocks::Install(en) : "engine.dll not loaded") Log("light blocks: not rewritten (%s)", why);
    else Log("light blocks: the light of dynamic lights and changing light styles is added to four texels at a time");
}

static void RemoveLightBlocks()
{
    if (const char* why = lightblocks::Remove()) Log("light blocks: not all restored (%s)", why);
}

// The world's depth before its materials (engine/depthfill.h).
static void InstallDepthFillOnce()   // game thread, between frames: no mesh is being built
{
    static bool tried;
    if (tried || !OptionOn("depth_fill")) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    if (const char* why = en ? depthfill::Install(en) : "engine.dll not loaded") Log("depth fill: not rewritten (%s)", why);
    else Log("depth fill: the world's depth mesh is written with the builder's fields read once per group of surfaces");
}

static void RemoveDepthFill()
{
    if (const char* why = depthfill::Remove()) Log("depth fill: not restored (%s)", why);
}

// The lightmap blocks of an update, made on the frame helpers (engine/lightmapteam.h).
static void InstallLightmapTeamOnce()   // game thread, between frames, after InstallLightBlocksOnce: no update is under way
{
    static bool tried;
    if (tried || !OptionOn("light_blocks_team")) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    const G64Core* const core = g_core.load(std::memory_order_acquire);
    if (const char* why = en ? lightmapteam::Install(en, core) : "engine.dll not loaded") Log("light blocks team: not installed (%s)", why);
    else Log("light blocks team: the lightmap blocks of large updates are made on the frame helpers");
}

static void RemoveLightmapTeam()
{
    if (const char* why = lightmapteam::Remove()) Log("light blocks team: not all restored (%s)", why);
}

static void LogLightmapTeam()
{
    const lightmapteam::Report r = lightmapteam::g_report;
    lightmapteam::g_report = {};
    if (!r.updates) return;
    Log("light blocks team: %llu updates, %llu blocks made on the frame helpers, %llu by the engine", r.updates, r.made, r.leftToEngine);
}

// The world list of a view and the search for water in it (engine/treewalks.h).
static void InstallTreeWalksOnce()   // game thread, between frames: no view is being built and no map loaded
{
    static bool tried;
    if (tried || !OptionOn("tree_walks")) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    if (const char* why = en ? treewalks::Install(en, g_core.load(std::memory_order_acquire)) : "engine.dll not loaded") Log("tree walks: not rewritten (%s)", why);
    else Log("tree walks: world lists are gathered in fewer steps, and water in view is looked for in the map's leaves with water first");
}

static void RemoveTreeWalks()
{
    if (const char* why = treewalks::Remove()) Log("tree walks: not all restored (%s)", why);
}

static void LogTreeWalks()
{
    const treewalks::Report r = treewalks::g_report;
    treewalks::g_report = {};
    if (!r.searches) return;
    Log("tree walks: %llu searches for water in view, %llu answered without a walk (%zu leaves with water on this map)",
        r.searches, r.withoutWalk, treewalks::g_waterLeaves.size());
}

// Which entities are in which leaves of the world (engine/leafsystem.h).
static void InstallLeafSystemOnce()   // game thread, between frames
{
    static bool tried;
    if (tried || !OptionOn("leaf_system")) return;
    auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    if (!cl) return;   // client.dll comes with the first map: try again then
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    if (const char* why = en ? leafsystem::Install(cl, en, g_core.load(std::memory_order_acquire)) : "engine.dll not loaded")
        Log("leaf system: not rewritten (%s)", why);
    else Log("leaf system: the leaves of entities that moved are found by several threads");
}

static void RemoveLeafSystem()
{
    if (const char* why = leafsystem::Remove()) Log("leaf system: not restored (%s)", why);
}

static void LogLeafSystem()
{
    const leafsystem::Report r = leafsystem::g_report;
    leafsystem::g_report = {};
    if (!r.frames) return;
    Log("leaf system: %.1f entities moved a frame, into %.1f leaves; %llu of %llu frames left to the game's own function",
        static_cast<double>(r.moved) / static_cast<double>(r.frames), static_cast<double>(r.leaves) / static_cast<double>(r.frames),
        static_cast<unsigned long long>(r.handedBack), static_cast<unsigned long long>(r.frames));
}

// Shadows on terrain are cut by several threads (engine/shadowcut.h).
static void InstallShadowCutOnce()   // game thread, between frames: no shadow list is being drawn
{
    static bool tried;
    if (tried || !OptionOn("disp_shadow_cut")) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    if (const char* why = en ? shadowcut::Install(en, g_core.load(std::memory_order_acquire)) : "engine.dll not loaded") Log("terrain shadow cut: not rewritten (%s)", why);
    else Log("terrain shadow cut: shadows are cut against terrain by %zu threads", shadowcut::g_cutters.size());
}

static void RemoveShadowCut()
{
    if (const char* why = shadowcut::Remove()) Log("terrain shadow cut: not all restored (%s)", why);
}

static void LogShadowCut()
{
    const shadowcut::Report r = shadowcut::g_report;
    shadowcut::g_report = {};
    if (!r.shared && !r.alone && !r.left) return;
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    const double ms = 1e3 / static_cast<double>(frequency.QuadPart);
    Log("terrain shadow cut: %llu decals cut ahead in %llu passes (%.2f ms in all, %.2f ms the longest), %llu cut when asked for, %llu by the engine",
        r.shared, r.passes, static_cast<double>(r.ticks) * ms, static_cast<double>(r.mostTicks) * ms, r.alone, r.left);
}

// Static prop ambient lighting (propambient.h): the sample rays of each light cache entry traced on pool threads while
// a map loads, same results.
static unsigned char* g_propAmbientAt;   // engine base while installed

static void InstallPropAmbientOnce()   // game thread, between frames: no light cache entry is being built
{
    static bool tried;
    if (tried || !OptionOn("prop_lighting_threads")) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    const char* why = en ? propambient::CheckSite(en) : "engine.dll not loaded";
    unsigned char* mem = why ? nullptr : AllocNear(en, propambient::StubSize);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !propambient::HookSite(en, mem)) why = "could not unprotect the ambient sampling";
    if (why) { Log("prop lighting threads: not installed (%s)", why); return; }
    g_propAmbientAt = en;
    const G64Core* const core = g_core.load(std::memory_order_acquire);
    if (OptionOn("prop_lighting_team") && G64HasTeam(core))
    {
        propambient::g_team = core;
        if (!propambient::WriteSites()) { propambient::g_team = nullptr; Log("prop lighting team: not used (the ray call could not be written)"); }
        else Log("prop lighting team: props lit for the first time in play trace their rays on the frame helpers");
    }
    Log("prop lighting threads: ambient sample rays of static props traced on %d pool threads while a map loads (same results)", propambient::Helpers());
}

static void LogPropAmbient()
{
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    Log("prop lighting threads: %llu entries, %llu rays on pool threads, %llu traced by the engine during a batch, %.0f ms in batches (since the game started)",
        static_cast<unsigned long long>(propambient::g_batches.load()), static_cast<unsigned long long>(propambient::g_pooledRays.load()),
        static_cast<unsigned long long>(propambient::g_missedRays.load()), double(propambient::g_batchTicks.load()) * 1e3 / double(frequency.QuadPart));
}

static void RemovePropAmbient()
{
    if (!g_propAmbientAt) return;
    if (const char* why = propambient::Unhook(g_propAmbientAt)) Log("prop lighting threads: not all restored (%s)", why);
    g_propAmbientAt = nullptr;
    LogPropAmbient();
}

// The first Lua call after a load (game thread, between frames): the leaf step and ray call written for the load's
// batches go back to the engine's code.
static void EndPropAmbientLoad()
{
    if (!g_propAmbientAt || !propambient::g_loadSites || propambient::At<unsigned char>(g_propAmbientAt, propambient::RvaLoading)) return;
    if (const char* why = propambient::EndLoad()) Log("prop lighting threads: load sites left in place (%s)", why);
    LogPropAmbient();
}

// Static props keep their colours from the load (proprelight.h) instead of being lit again in the first frame in the map.
static unsigned char* g_propRelightAt;   // engine base while installed

static void LogPropRelight(const proprelight::Report& r)
{
    Log("prop lighting once: %d of %d props keep the colours of the load, %d lit again in %.0f ms%s (their inputs were hashed in %.0f ms during the load)",
        r.kept, r.props, r.lit, r.recomputeMs, r.sharedInputsChanged ? ", since HDR, light style 0 or the colour table changed" : "", r.hashMs);
    if (r.unlit)
        Log("prop lighting once: %d props were not lit, during the load or in the first frame: the model cache had no mesh data for them; each is lit when it is first drawn", r.unlit);
}

static void InstallPropRelightOnce()   // game thread, between frames: neither function of the static prop manager is running
{
    static bool tried;
    if (tried || !OptionOn("prop_lighting_once")) return;
    tried = true;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    const char* why = en ? proprelight::CheckSite(en) : "engine.dll not loaded";
    proprelight::g_onRecomputed = LogPropRelight;
    if (!why && !proprelight::Hook(en))
    {
        proprelight::Unhook(en);
        why = "could not unprotect the static prop manager's functions";
    }
    if (why) { Log("prop lighting once: not installed (%s)", why); return; }
    g_propRelightAt = en;
    Log("prop lighting once: static props whose light did not change since the load are not lit again in the first frame");
}

static void RemovePropRelight()
{
    if (!g_propRelightAt) return;
    if (!proprelight::Unhook(g_propRelightAt)) Log("prop lighting once: not all restored (another module replaced a function since)");
    g_propRelightAt = nullptr;
}

// The Lua functions ents.GetAll and ents.FindByClass (entsgetall.h, entsfind.h) go through. nullptr when bound, else why not.
static const char* BindEntityLists(unsigned char* cl)
{
    HMODULE luaMod = GetModuleHandleW(L"lua_shared.dll");
    auto lua = reinterpret_cast<unsigned char*>(luaMod);
    auto get = [&](const char* name) { return luaMod ? reinterpret_cast<void*>(GetProcAddress(luaMod, name)) : nullptr; };
    auto rawgeti = reinterpret_cast<entsgetall::RawGetI>(get("lua_rawgeti"));
    auto rawseti = reinterpret_cast<entsgetall::RawSetI>(get("lua_rawseti"));
    auto pushvalue = reinterpret_cast<entsgetall::PushValue>(get("lua_pushvalue"));
    auto settop = reinterpret_cast<entsgetall::SetTop>(get("lua_settop"));
    if (!rawgeti || !rawseti || !pushvalue || !settop) return "lua_shared.dll exports not found";
    if (const char* why = entsgetall::CheckShared(cl, lua, reinterpret_cast<void*>(rawgeti))) return why;
    entsgetall::Bind(cl, lua, rawgeti, rawseti);
    entsgetall::BindStack(pushvalue, settop);
    return nullptr;
}

// ents.FindByClass and the class names of entities (entsfind.h). Before InstallLuaCallsOnce, which hooks
// the entity push this one checks.
static void InstallEntsFindOnce()   // game thread, between frames: no Lua call is running
{
    static bool tried;
    if (tried || !OptionOn("ents_find")) return;
    auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    if (!cl) return;   // client.dll comes with the first map: try again then
    tried = true;
    const char* why = BindEntityLists(cl);
    if (!why) why = entsfind::Install(cl);
    if (why) { Log("entity searches: not rewritten (%s)", why); return; }
    Log("entity searches: ents.FindByClass fetches entities ahead and fills its table at once; class names kept per class");
}

static void RemoveEntsFind()
{
    if (const char* why = entsfind::Remove()) Log("entity searches: not all restored (%s)", why);
}

// ents.GetAll (entsgetall.h): the entity walk with the entity push inline, same table out.
static unsigned char* g_entsGetAllAt;   // client base while installed

static void InstallEntsGetAllOnce()   // game thread, between frames: no Lua call is running
{
    static bool tried;
    if (tried || !OptionOn("ents_getall")) return;
    auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    if (!cl) return;   // client.dll comes with the first map: try again then
    tried = true;
    const char* why = BindEntityLists(cl);
    if (!why) why = entsgetall::CheckEntry(cl);
    unsigned char* mem = why ? nullptr : AllocNear(cl, 48);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !entsgetall::HookSite(cl, mem)) why = "could not unprotect ents.GetAll";
    if (why) { Log("ents.GetAll: not rewritten (%s)", why); return; }
    g_entsGetAllAt = cl;
    Log("ents.GetAll: rewritten (entities fetched ahead and copied from their registry references, same table)");
}

static void RemoveEntsGetAll()
{
    if (!g_entsGetAllAt) return;
    entsgetall::Unhook(g_entsGetAllAt);
    g_entsGetAllAt = nullptr;
}

// Trace result tables (traceresult.h): pushed once, fields stored by the same setters' values.
static unsigned char* g_traceResultAt;   // client base while installed

static void InstallTraceResultOnce()   // game thread, between frames: no Lua call is running
{
    static bool tried;
    if (tried || !OptionOn("trace_results")) return;
    auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    if (!cl) return;   // client.dll comes with the first map: try again then
    tried = true;
    HMODULE luaMod = GetModuleHandleW(L"lua_shared.dll");
    auto lua = reinterpret_cast<unsigned char*>(luaMod);
    auto get = [&](const char* n) { return luaMod ? reinterpret_cast<void*>(GetProcAddress(luaMod, n)) : nullptr; };
    auto gettop = reinterpret_cast<traceresult::GetTop>(get("lua_gettop"));
    auto rawgeti = reinterpret_cast<traceresult::RawGetI>(get("lua_rawgeti"));
    auto setfield = reinterpret_cast<traceresult::SetField>(get("lua_setfield"));
    auto remove = reinterpret_cast<traceresult::Remove>(get("lua_remove"));
    const char* why = !gettop || !rawgeti || !setfield || !remove ? "lua_shared.dll exports not found" : traceresult::CheckSite(cl, lua);
    if (!why && reinterpret_cast<unsigned char*>(rawgeti) != lua + entsgetall::RvaRawGetI) why = "lua_rawgeti is not the export ReferencePush calls";
    unsigned char* mem = why ? nullptr : AllocNear(cl, 48);
    if (!why && !mem) why = "no memory near the module";
    if (!why) traceresult::Bind(cl, lua, gettop, rawgeti, setfield, remove);
    if (!why && !traceresult::HookSite(cl, mem)) why = "could not unprotect the trace result builder";
    if (why) { Log("trace results: not rewritten (%s)", why); return; }
    g_traceResultAt = cl;
    Log("trace results: rewritten (result table pushed once, fields stored directly, same values in the same order)");
}

static void RemoveTraceResult()
{
    if (!g_traceResultAt) return;
    traceresult::Unhook(g_traceResultAt);
    g_traceResultAt = nullptr;
}

// The C functions Lua calls most (luac_calls.h): argument, field and entity helpers, Vector.__index, surface.DrawPoly.
static int g_luaCallsOn;   // how many are hooked

static void InstallLuaCallsOnce()   // game thread, between frames: no Lua call is running
{
    static bool tried;
    if (tried || !OptionOn("lua_c_calls")) return;
    auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    if (!cl) return;   // client.dll comes with the first map: try again then
    tried = true;
    HMODULE luaMod = GetModuleHandleW(L"lua_shared.dll");
    auto lua = reinterpret_cast<unsigned char*>(luaMod);
    const char* why = luaMod ? luac::BindApi(luaMod) : "lua_shared.dll not loaded";
    if (!why) why = luac::CheckCommon(cl, lua);
    unsigned char* stubs = why ? nullptr : AllocNear(cl, luac::SiteCount * luac::StubSize);
    if (!why && !stubs) why = "no memory near the module";
    if (why) { Log("Lua C calls: not rewritten (%s)", why); return; }
    luac::Bind(cl, lua);
    for (size_t i = 0; i < luac::SiteCount; i++)
    {
        luac::Site& site = luac::Sites[i];
        if (!luac::Known(site, cl)) { Log("Lua C calls: %s not rewritten (differs from the known build)", site.name); continue; }
        if (luac::Hook(site, cl, stubs + i * luac::StubSize)) g_luaCallsOn++;
        else Log("Lua C calls: %s not rewritten (could not unprotect it)", site.name);
    }
    Log("Lua C calls: %d of %zu functions rewritten (same results, fewer steps)", g_luaCallsOn, luac::SiteCount);
}

static void RemoveLuaCalls()
{
    for (luac::Site& site : luac::Sites)
        if (const char* why = luac::Unhook(site)) Log("Lua C calls: %s not restored (%s)", site.name, why);
    g_luaCallsOn = 0;
}

static void RemoveLightCache()
{
    if (!g_lightCacheAt) return;
    lightcache::Unhook(g_lightCacheAt);
    g_lightCacheAt = nullptr;
}

// IVP inverse square root (physsqrt.h): vphysics' isqrt and isqrt_float, same bits out.
static unsigned char* g_physSqrtAt;   // vphysics base while installed

static void InstallPhysSqrtOnce()   // game thread, between frames: no physics step is running
{
    static bool tried;
    if (tried || !OptionOn("physics_isqrt")) return;
    tried = true;
    auto vp = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"vphysics.dll"));
    const char* why = vp ? physsqrt::CheckSite(vp) : "vphysics.dll not loaded";
    unsigned char* mem = why ? nullptr : AllocNear(vp, 32);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !physsqrt::HookSite(vp, mem)) why = "could not unprotect the inverse square root";
    if (why) { Log("physics inverse sqrt: not rewritten (%s)", why); return; }
    g_physSqrtAt = vp;
    Log("physics inverse sqrt: rewritten (guess built in registers; float entry by sqrtsd/divsd, same bits for every input)");
}

static void RemovePhysSqrt()
{
    if (!g_physSqrtAt) return;
    physsqrt::Unhook(g_physSqrtAt);
    g_physSqrtAt = nullptr;
}

// Material lookup by name (matcache.h): found names answered from the live dictionary
// without the engine's string work; everything else runs the engine's own function.
static unsigned char* g_matCacheAt;   // materialsystem base while installed

static void InstallMatCacheOnce()   // game thread, between frames: no lookup is running
{
    static bool tried;
    if (tried || !OptionOn("material_cache")) return;
    tried = true;
    auto ms = StockModule(L"materialsystem.dll");
    const char* why = ms ? matcache::CheckSite(ms) : WhyNoStock(L"materialsystem.dll", "our own materialsystem.dll is in use, the fix is for the game's own", "materialsystem.dll not loaded");
    unsigned char* mem = why ? nullptr : AllocNear(ms, 48);
    if (!why && !mem) why = "no memory near the module";
    if (!why && !matcache::HookSite(ms, mem)) why = "could not unprotect FindMaterial";
    if (why) { Log("material lookup: not rewritten (%s)", why); return; }
    g_matCacheAt = ms;
    Log("material lookup: found names answered from the material dictionary without the name work (misses and loads unchanged)");
}

static void RemoveMatCache()
{
    if (!g_matCacheAt) return;
    matcache::Unhook(g_matCacheAt);
    g_matCacheAt = nullptr;
}

static void LogMatCache()   // any thread: reads counters only
{
    if (!g_matCacheAt) return;
    static uint64_t lastHits, lastPassed, lastLearned;
    uint64_t hits = matcache::g_hits, passed = matcache::g_passed, learned = matcache::g_learned;
    if (hits == lastHits && passed == lastPassed) return;
    Log("material lookup (30 s): %llu found names answered, %llu passed to the engine (not loaded yet, missing or not covered), %llu new names learned, %llu clears in total",
        hits - lastHits, passed - lastPassed, learned - lastLearned, matcache::g_cleared.load());
    lastHits = hits; lastPassed = passed; lastLearned = learned;
}

static void RemoveDispShadow()
{
    if (!g_dispShadowAt) return;
    if (g_dispShadowCacheOn)
        if (const char* why = dispshadow::UnhookCache(g_dispShadowAt)) Log("displacement shadows: fragment allocation left in place (%s)", why);
    g_dispShadowCacheOn = false;
    if (const char* why = dispshadow::Unhook(g_dispShadowAt)) Log("displacement shadows: step left in place (%s)", why);
    g_dispShadowAt = nullptr;
}

static void LogShadowStat()
{
    if (!g_shadowAt) return;
    using namespace shadowstat;
    uint64_t c = g_calls.exchange(0), busy = g_busyCalls.exchange(0), d = g_decals.exchange(0), l = g_lists.exchange(0);
    uint64_t t = g_ticks.exchange(0), mt = g_maxTicks.exchange(0), md = g_maxDecals.exchange(0);
    if (!c) return;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    double ms = t * 1000.0 / f.QuadPart, maxMs = mt * 1000.0 / f.QuadPart;
    Log("shadows: %llu draws (%llu with work), %.2f ms total, %.3f ms per draw, worst %.2f ms; %.1f decals and %.1f sort orders per busy draw, most decals %llu",
        c, busy, ms, ms / c, maxMs, busy ? double(d) / busy : 0.0, busy ? double(l) / busy : 0.0, md);
    static uint64_t seenSteps, seenFragments, seenVertices, seenCached, seenKept;
    const uint64_t allSteps = dispshadow::g_decals.load(), allFragments = dispshadow::g_fragments.load(), allVertices = dispshadow::g_vertices.load();
    const uint64_t allCached = dispshadow::g_cachedDecals.load(), allKept = dispshadow::g_keptDecals.load();
    const uint64_t steps = allSteps - seenSteps, fragments = allFragments - seenFragments, vertices = allVertices - seenVertices, cached = allCached - seenCached, kept = allKept - seenKept;
    seenSteps = allSteps; seenFragments = allFragments; seenVertices = allVertices; seenCached = allCached; seenKept = allKept;
    if (steps)
        Log("displacement shadows: %llu decals (%.1f per busy draw, %.1f%% from the vertex cache, %.1f%% without a copy), %.1f fragments and %.1f vertices per decal", steps,
            busy ? double(steps) / busy : 0.0, 100.0 * double(cached) / steps, 100.0 * double(kept) / steps, double(fragments) / steps, double(vertices) / steps);
}

// The ConVar UpdateNewEffects (client 298FC0) reads at 299298 to choose serial or parallel
// particle simulation; logged once with its name so the choice is known, not guessed.
static void LogParticleThreading()   // game thread
{
    static bool done;
    if (done) return;
    auto cl = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"client.dll"));
    if (!cl) return;
    done = true;
    __try
    {
        auto cv = *reinterpret_cast<unsigned char**>(cl + 0xA31CB8);
        auto name = *reinterpret_cast<const char**>(cv + 0x18);
        Log("particles: %s = %d (UpdateNewEffects %s)", name, *reinterpret_cast<int*>(cv + 0x58),
            *reinterpret_cast<int*>(cv + 0x58) ? "parallel" : "serial");
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { Log("particles: threading convar unreadable"); }
}

// JIT state (jitstat.h): sampled once a second on the game thread. Reported every 30 s with diag_jit=1, positions included,
// and once a minute without them while sessions are recorded: whether traces were thrown away or never made belongs to
// what a recording is read for.
static jitstat::State g_jitLast;
static uint32_t g_jitFlushes, g_jitPeak;
static int JitReportSeconds() { return OptionOn("diag_jit") ? 30 : sessionmodule::Wanted() ? 60 : 0; }

static void JitSample(const unsigned char* g)   // game thread
{
    static ULONGLONG next;
    ULONGLONG now = GetTickCount64();
    if (now < next) return;
    next = now + 1000;                    // checked once a second whether the option is on or not
    if (!JitReportSeconds()) return;
    uint32_t before = g_jitLast.ok ? g_jitLast.alive : 0;
    g_jitLast = jitstat::Read(g);
    if (!g_jitLast.ok) return;
    jitstat::Sample(g_jitLast);
    // a full trace flush (limit reached, or mcode full) drops every trace at once
    if (before >= 64 && g_jitLast.alive < before / 4) g_jitFlushes++;
    if (g_jitLast.alive > g_jitPeak) g_jitPeak = g_jitLast.alive;
}

// The same under the new VM: aborts arrive from the JIT itself (lj_trace.c penalty_pc) with
// chunk and line, and the counts come from jit_State through the VM's API.
struct VmSeen { const void* pc; int reason, val, op, line; bool black; char chunk[96]; };
constexpr int MaxVmSeen = 1024;
static VmSeen g_vmSeen[MaxVmSeen];
static int g_nVmSeen;
static NvJit g_vmJit;
static uint32_t g_vmJitPeak, g_vmJitFlushes0;
static bool g_vmJitOk;

static void OnVmAbort(const NvAbort* a)   // game thread, inside the JIT
{
    int i = 0;
    while (i < g_nVmSeen && !(g_vmSeen[i].pc == a->pc && g_vmSeen[i].reason == a->reason)) i++;
    if (i == g_nVmSeen)
    {
        if (i == MaxVmSeen) return;
        g_nVmSeen++;
        VmSeen& e = g_vmSeen[i];
        e = { a->pc, a->reason, 0, a->op, a->line, false, {} };
        const char* c = a->chunk ? a->chunk : "?";
        if (*c == '=' || *c == '@') c++;
        size_t len = strlen(c);
        if (len > sizeof e.chunk - 1) c += len - (sizeof e.chunk - 1);   // keep the tail (file name)
        strncpy_s(e.chunk, c, _TRUNCATE);
    }
    VmSeen& e = g_vmSeen[i];
    if (!a->val) e.black = true;
    else if (a->val > e.val) e.val = a->val;
}

static void JitSampleVm(lua_State* L)   // game thread
{
    static ULONGLONG next;
    ULONGLONG now = GetTickCount64();
    if (now < next) return;
    next = now + 1000;                    // checked once a second whether the option is on or not
    if (!JitReportSeconds()) return;
    if (!g_vmJitOk) { NewVmJitAbort(OnVmAbort); NewVmJitEvents(true); }
    NewVmJitState(L, &g_vmJit);
    if (!g_vmJitOk) { g_vmJitOk = true; g_vmJitFlushes0 = g_vmJit.flushes; }
    if (g_vmJit.alive > g_vmJitPeak) g_vmJitPeak = g_vmJit.alive;
}

static void LogJitVm(int seconds, bool positions)   // game thread
{
    if (!g_vmJitOk) return;
    const NvJit& s = g_vmJit;
    int byReason[256] = {}, black = 0;
    for (int i = 0; i < g_nVmSeen; i++) { byReason[g_vmSeen[i].reason & 0xFF]++; black += g_vmSeen[i].black; }
    char line[1024]; int at = snprintf(line, sizeof line, "jit: %s, %u traces alive (peak %u, limit maxtrace %d, maxmcode %d KB), %u full flushes in %d s, hotloop %d; %d positions penalised (%d blacklisted), by reason:",
                                      s.on ? "on" : "OFF", s.alive, g_vmJitPeak, s.maxtrace, s.maxmcode, s.flushes - g_vmJitFlushes0, seconds, s.hotloop, g_nVmSeen, black);
    g_vmJitFlushes0 = s.flushes; g_vmJitPeak = 0;
    for (int r = 0; r < 256 && at < static_cast<int>(sizeof line) - 48; r++)
        if (byReason[r]) at += snprintf(line + at, sizeof line - at, " [%s] %d", jitstat::Reason(r), byReason[r]);
    Log("%s", line);
    NvJitCounts c;
    NewVmJitCounts(&c);
    Log("jit: in %d s %u traces compiled, %u aborted; %u C calls stitched (%u as metamethods); C calls that ended a trace: %u before a multi-value use, %u from a metamethod, %u tail-called in the trace's base frame, %u special, %u type checks recorded as results, %u entity calls recorded without leaving the trace, %u traces ended at calls with many targets",
        seconds, c.traces, c.aborts, c.stitches, c.stitchesMm, c.cstops[0], c.cstops[1], c.cstops[3], c.cstops[2], c.typeChecks, c.objectCalls, c.manyCalls);
    // the 12 worst positions: blacklisted first, then the highest penalty
    for (int k = 0; positions && k < 12; k++)
    {
        int best = -1;
        auto score = [](const VmSeen& e) { return e.black ? 0x10000 : e.val; };
        for (int i = 0; i < g_nVmSeen; i++)
            if (score(g_vmSeen[i]) && (best < 0 || score(g_vmSeen[i]) > score(g_vmSeen[best]))) best = i;
        if (best < 0) break;
        VmSeen& e = g_vmSeen[best];
        char pen[16];
        if (e.black) strcpy_s(pen, "blacklisted"); else snprintf(pen, sizeof pen, "penalty %5d", e.val);
        Log("jit:   %-13s %-28s at %-6s (op %d) %s:%d", pen, jitstat::Reason(e.reason), jitstat::Op(e.op), e.op, e.chunk, e.line);
        e.black = false; e.val = 0;
    }
    g_nVmSeen = 0;
}

static void LogJit()   // game thread, every 30 s
{
    static int calls;
    const int seconds = JitReportSeconds();
    if (!seconds || ++calls % (seconds / 30)) return;
    const bool positions = OptionOn("diag_jit");
    if (g_newVm) { LogJitVm(seconds, positions); return; }
    const jitstat::State& s = g_jitLast;
    if (!s.ok) return;
    int byReason[256] = {};
    for (int i = 0; i < jitstat::g_nSeen; i++) byReason[jitstat::g_seen[i].reason & 0xFF]++;
    char line[1024]; int at = snprintf(line, sizeof line, "jit: %s, %u traces alive (peak %u, limit maxtrace %d, maxmcode %d KB), %u full flushes in %d s, hotloop %d; %d positions penalised, by reason:",
                                      s.on ? "on" : "OFF", s.alive, g_jitPeak, s.maxtrace, s.maxmcode, g_jitFlushes, seconds, s.hotloop, jitstat::g_nSeen);
    g_jitFlushes = 0; g_jitPeak = 0;
    for (int r = 0; r < 256 && at < static_cast<int>(sizeof line) - 48; r++)
        if (byReason[r]) at += snprintf(line + at, sizeof line - at, " [%s] %d", jitstat::Reason(r), byReason[r]);
    Log("%s", line);
    // the 12 positions with the highest penalty (closest to, or past, blacklisting)
    for (int k = 0; positions && k < 12 && jitstat::g_nSeen; k++)
    {
        int best = -1;
        for (int i = 0; i < jitstat::g_nSeen; i++)
            if (jitstat::g_seen[i].val && (best < 0 || jitstat::g_seen[i].val > jitstat::g_seen[best].val)) best = i;
        if (best < 0) break;
        jitstat::Seen e = jitstat::g_seen[best];
        jitstat::g_seen[best].val = 0;
        jitstat::Where w = jitstat::Locate(e.pc);
        Log("jit:   penalty %5u  %-28s at %-6s (op %d) %s:%d", e.val, jitstat::Reason(e.reason), jitstat::Op(w.op), w.op, w.ok ? w.chunk : "?", w.line);
    }
    jitstat::g_nSeen = 0;
}

static void InstallTexStreamOnce()   // game thread
{
    static bool tried;
    if (tried || !OptionOn("texture_lowres")) return;
    tried = true;
    const char* why = InstallTexStream();
    Log(why ? "low-resolution textures not installed: %s" : "low-resolution textures: on%s", why ? why : "");
}

static void RemoveTexStream()   // game thread
{
    if (!g_texCall) return;
    g_texFrame = nullptr;
    DWORD old;
    if (g_texBindSlot && VirtualProtect(g_texBindSlot, sizeof(void*), PAGE_READWRITE, &old))
    {
        if (*g_texBindSlot == reinterpret_cast<void*>(&texstream::HookBind)) InterlockedExchangePointer(g_texBindSlot, reinterpret_cast<void*>(texstream::g_origBind));
        VirtualProtect(g_texBindSlot, sizeof(void*), old, &old);
        g_texBindSlot = nullptr;
    }
    texstream::ReleaseAll();
    if (!VirtualProtect(g_texCall, 5, PAGE_EXECUTE_READWRITE, &old)) return;
    memcpy(g_texCall + 1, &g_texOrigRel, 4);
    VirtualProtect(g_texCall, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), g_texCall, 5);
    g_texCall = nullptr;
}

// At most 3 ms of a frame goes to bringing textures to full size.
static void TexStreamFrame() { texstream::Promote(static_cast<uint64_t>(3.0 * g_tscMs), TexNow); }

static void LogTexStream()
{
    if (!g_texCall) return;
    texstream::Sweep();
    Log("textures: %llu file loads, %llu started at %u pixels, %llu brought to full size (%.0f ms in total), %d waiting, %llu unused released",
        texstream::g_seen.load(), texstream::g_limited.load(), texstream::g_lowLimit, texstream::g_promoted.load(),
        texstream::g_promoteTicks / g_tscMs, texstream::g_wanted.load(), texstream::g_unused.load());
}

static void ConsoleBanner();
static std::atomic<bool> g_loadFramesWanted{false};   // load_frames: its calls are still to be rewritten
static void InstallLoadFrames();
static void RunTasks(lua_State* main)
{
    int tasks = g_tasks.exchange(0);
    if (tasks & TaskInit)
    {
        ApplyModelAsync();
        g_gameTid = GetCurrentThreadId();
        InstallOpenLog();
        PatchGcSites();
        if (ProfilerWanted()) VprofStart();
        TuneScheduling();
        InstallTexStreamOnce();
        InstallMeshStageOnce();
        InstallRenderThreadOnce();
        InstallBonesOnce();
        InstallPoseBuffersOnce();
        InstallIkGuardOnce();
        InstallFarViewOnce();
        InstallShadowStatOnce();
        InstallDispShadowOnce();
        InstallModelRefreshOnce();
        InstallGlyphLookupOnce();
        InstallTextDrawOnce();
        InstallFontCacheOnce();
        InstallPanelOrderOnce();
        InstallSpawnIconsOnce();
        InstallSteamProgressOnce();
        InstallVoxelBitsOnce();
        InstallTranslucencyOnce();
        InstallLightCacheOnce();
        InstallLightStylesOnce();
        InstallLightMarksOnce();
        InstallLightBlocksOnce();
        InstallLightmapTeamOnce();
        InstallDepthFillOnce();
        InstallTreeWalksOnce();
        InstallLeafSystemOnce();
        InstallShadowCutOnce();
        InstallFullBatchesOnce();
        InstallPropDrawOnce();
        InstallPropAmbientOnce();
        InstallPropRelightOnce();
        InstallPhysSqrtOnce();
        InstallPacketsOnce();
        InstallSqlFilesOnce();
        InstallEntityWalksOnce();
        InstallMatCacheOnce();
        InstallEntsFindOnce();
        InstallEntsGetAllOnce();
        InstallTraceResultOnce();
        InstallLuaCallsOnce();
        InstallEngineFrameOnce();
        InstallGcWorkerOnce();
        InstallRenderWaitOnce();
        InstallPassJobsOnce();
        InstallParticleJobsOnce();
        ConsoleBanner();
        LogThreadPool();
        LogQms();
        // Another client state since the last set-up, possibly at the address of the closed one: what was kept for the old
        // state and the old map goes.
        static unsigned stateChanges;
        if (const unsigned changes = g_stateChanges.load(); changes != stateChanges)
        {
            stateChanges = changes;
            g_setupFor = nullptr;
            g_nTypes = 0;
            g_setupRetries = 0;
            if (g_dispShadowCacheOn) dispshadow::ClearCache();
        }
        if (!NativeSetup(main) && ++g_setupRetries <= 120) g_retryAt = GetTickCount64() + 1000;
        TraceLoggingWrite(g_tl, "ClientState", TraceLoggingOpcode(11), TraceLoggingPointer(main, "L"));
    }
    if (tasks & TaskVprof)
    {
        VprofReport(); HitchSummary(); LogTexStream(); LogMeshStage(); LogQms(); LogBones(); LogPassJobs(); LogParticleJobs(); LogRenderWait(); LogIkGuard(); LogModelRefresh(); LogShadowStat(); LogJit(); LogParticleThreading(); LogTextDraw(); LogFontCache(); LogFontAhead(); LogLightMarks(); LogLightmapTeam(); LogTreeWalks(); LogLeafSystem(); LogShadowCut();
        if (g_newVm) LogGcSummary(true);
    }
    if (tasks & TaskUnpatch) { RemoveRenderWait(); RemoveParticleJobs(); RemovePassJobs(); RemoveEngineFrame(); RemoveGcWorker(); }
    if (tasks & TaskUnpatch) { VprofStop(); sessionmodule::Stop(); UnpatchGcSites(); if (g_newVm) NewVmJitAbort(nullptr); RemoveOpenLog(); RemoveTexStream(); RemoveMeshStage(); RemoveRenderThread(); RemoveBones(); RemovePoseBuffers(); RemoveIkGuard(); RemoveFarView(); RemoveModelRefresh(); RemoveShadowStat(); RemoveShadowCut(); RemoveDispShadow(); RemoveFontCache(); RemoveTextDraw(); RemoveGlyphLookup(); RemoveVoxelBits(); RemoveTranslucency(); RemovePanelOrder(); RemoveSpawnIcons(); RemoveSteamProgress(); RemoveLightCache(); RemoveLightStyles(); RemoveLightMarks(); RemoveLightmapTeam(); RemoveLightBlocks(); RemoveDepthFill(); RemoveTreeWalks(); RemoveLeafSystem(); RemoveFullBatches(); RemovePropDraw(); RemovePropAmbient(); RemovePropRelight(); RemovePhysSqrt(); RemovePackets(); RemoveSqlFiles(); RemoveEntityWalks(); RemoveMatCache(); RemoveLuaCalls(); RemoveEntsGetAll(); RemoveEntsFind(); RemoveTraceResult(); g_unpatched = true; }
    if ((tasks & TaskProfOff) && g_profiling)
    {
        p_profile_stop(g_profL);
        g_profiling = false;
        Log("profiler stopped, %lld samples", g_samples.load());
    }
    if ((tasks & TaskProfOn) && !g_profiling)
    {
        // 'l' line-level, 'i1' 1 ms interval
        p_profile_start(main, "li1", ProfileCallback, nullptr);
        g_profiling = true; g_profL = main; g_samples = 0;
        Log("profiler started");
    }
}

static std::atomic<long long> g_pcallCalls{0}, g_taskRuns{0};

extern "C" void PcallPre(lua_State* L)
{
    g_pcallCalls++;
    if (g_loadFramesWanted.load(std::memory_order_acquire)) InstallLoadFrames();
    static bool busy = false;                // our own lua_pcall calls come back here
    // The first Lua call the game makes after the module loads (the menu's, or a map's):
    // install what has to go in on the game thread and say so in the console.
    static bool greeted = false;
    if (!busy && !greeted)
    {
        greeted = busy = true;
        InstallTexStreamOnce();
        InstallMeshStageOnce();
        InstallRenderThreadOnce();
        InstallBonesOnce();
        InstallPoseBuffersOnce();
        InstallIkGuardOnce();
        InstallFarViewOnce();
        InstallShadowStatOnce();
        InstallDispShadowOnce();
        InstallModelRefreshOnce();
        InstallGlyphLookupOnce();
        InstallTextDrawOnce();
        InstallFontCacheOnce();
        InstallPanelOrderOnce();
        InstallSpawnIconsOnce();
        InstallSteamProgressOnce();
        InstallVoxelBitsOnce();
        InstallTranslucencyOnce();
        InstallLightCacheOnce();
        InstallLightStylesOnce();
        InstallLightMarksOnce();
        InstallLightBlocksOnce();
        InstallLightmapTeamOnce();
        InstallDepthFillOnce();
        InstallTreeWalksOnce();
        InstallLeafSystemOnce();
        InstallShadowCutOnce();
        InstallFullBatchesOnce();
        InstallPropDrawOnce();
        InstallPropAmbientOnce();
        InstallPropRelightOnce();
        InstallPhysSqrtOnce();
        InstallPacketsOnce();
        InstallSqlFilesOnce();
        InstallEntityWalksOnce();
        InstallMatCacheOnce();
        InstallEntsFindOnce();
        InstallEntsGetAllOnce();
        InstallTraceResultOnce();
        InstallLuaCallsOnce();
        if (sessionmodule::Wanted()) { g_gameTid = GetCurrentThreadId(); VprofStart(); }   // the first map's load is part of its session
        ConsoleBanner();
        busy = false;
    }
    lua_State* main = g_L.load();
    if (busy || !main || L != main) return;  // client state only (its main thread)
    auto g = *reinterpret_cast<uint8_t**>(reinterpret_cast<char*>(L) + 0x10);
    if (g_newVm)
    {
        if (g_gcJobOn) gcworker::Reclaim();   // a pool job run inside a hooked wait enters the state: the collector's turn ends first
        if (g_gcWorkerOn || g_gcJobOn) NewVmGcOffSet(L);   // lua_close takes it back
        if (NewVmHookFlags(L)) return;   // inside a hook or a __gc call
        if (!busy) { busy = true; HitchCheck(); ReportPropDraw(); EndPropAmbientLoad(); TryGrowPool(); JitSampleVm(L); busy = false; }
        if (memstat::LuaHeapAsked()) { NvGc st; NewVmGcState(L, &st, false); memstat::AnswerLuaHeap(st.total); }
        if (!g_tasks.load()) return;
        busy = true; RunTasks(main); g_taskRuns++; busy = false;
        return;
    }
    // global_State +0xC1 hookmask: 0x10 inside a hook, 0x40 inside a GC finalizer.
    // Never run Lua work there. A legit hook/finalizer ends within a frame; if these bits
    // stay set for seconds, an outside thread wedged them (an old build of ours did):
    // clear them, here on the game thread.
    static ULONGLONG busySince = 0;
    if (g[0xC1] & 0x50)
    {
        ULONGLONG now = GetTickCount64();
        if (!busySince) busySince = now;
        else if (now - busySince > 3000)
        {
            Log("lua hookmask stuck at %02x for 3 s: clearing", g[0xC1]);
            g[0xC1] &= static_cast<uint8_t>(~0x50);
            busySince = 0;
        }
        return;
    }
    busySince = 0;
    if (!busy) { busy = true; HitchCheck(); ReportPropDraw(); EndPropAmbientLoad(); TryGrowPool(); JitSample(g); busy = false; }
    if (memstat::LuaHeapAsked()) memstat::AnswerLuaHeap(*reinterpret_cast<uint64_t*>(g + 0x20));   // gc.total
    static ULONGLONG lastRelink = 0;
    ULONGLONG now = GetTickCount64();
    bool relink = g_relinkOn && now - lastRelink >= 100;
    if (!relink && !g_tasks.load()) return;
    busy = true;
    if (g_tasks.load()) { RunTasks(main); g_taskRuns++; }
    if (relink) { lastRelink = now; RelinkPass(reinterpret_cast<char*>(g)); }
    busy = false;
}

// lua_pcall starts with "mov [rsp+8],rbx" (48 89 5C 24 08), 5 bytes, 16-byte aligned:
// replaced by "jmp rel32" to a stub near lua_shared with one 8-byte atomic write.
static bool PatchPcall(HMODULE lua)
{
    auto at = reinterpret_cast<unsigned char*>(GetProcAddress(lua, "lua_pcall"));
    static const unsigned char expect[5] = { 0x48, 0x89, 0x5C, 0x24, 0x08 };
    if (!at || (reinterpret_cast<uintptr_t>(at) & 7) || memcmp(at, expect, 5) != 0)
    {
        Log("lua_pcall: unexpected first bytes %02x %02x %02x %02x %02x; not hooked (another instance still attached?)",
            at ? at[0] : 0, at ? at[1] : 0, at ? at[2] : 0, at ? at[3] : 0, at ? at[4] : 0);
        return false;
    }
    unsigned char* mem = AllocNear(at, 4096);
    if (!mem) { Log("lua_pcall: no memory near lua_shared"); return false; }
    // trampoline: original instruction, jmp [rip+0] -> lua_pcall+5
    unsigned char* tr = mem;
    memcpy(tr, expect, 5);
    tr[5] = 0xFF; tr[6] = 0x25; *reinterpret_cast<int32_t*>(tr + 7) = 0;
    *reinterpret_cast<void**>(tr + 11) = at + 5;
    g_pcallTramp = reinterpret_cast<uint64_t>(tr);
    // stub: jmp [rip+0] -> PcallEntry
    unsigned char* stub = mem + 32;
    stub[0] = 0xFF; stub[1] = 0x25; *reinterpret_cast<int32_t*>(stub + 2) = 0;
    *reinterpret_cast<void**>(stub + 6) = reinterpret_cast<void*>(&PcallEntry);
    FlushInstructionCache(GetCurrentProcess(), mem, 64);

    uint64_t orig = *reinterpret_cast<volatile uint64_t*>(at), patched = orig;
    auto pb = reinterpret_cast<unsigned char*>(&patched);
    pb[0] = 0xE9; *reinterpret_cast<int32_t*>(pb + 1) = static_cast<int32_t>(stub - (at + 5));
    DWORD old;
    VirtualProtect(at, 8, PAGE_EXECUTE_READWRITE, &old);
    g_pcallOrig = orig;
    InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(at), static_cast<LONG64>(patched), static_cast<LONG64>(orig));
    VirtualProtect(at, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 8);
    g_pcallAt = at;
    Log("lua_pcall hooked (game-thread work runs there)");
    return true;
}

static void UnpatchPcall()
{
    if (!g_pcallAt) return;
    DWORD old;
    VirtualProtect(g_pcallAt, 8, PAGE_EXECUTE_READWRITE, &old);
    auto cur = *reinterpret_cast<volatile uint64_t*>(g_pcallAt);
    InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(g_pcallAt), static_cast<LONG64>(g_pcallOrig), static_cast<LONG64>(cur));
    VirtualProtect(g_pcallAt, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), g_pcallAt, 8);
    g_pcallAt = nullptr;
    Log("lua_pcall restored");
}

static void Schedule(int task) { g_tasks |= task; }

// Test hooks for native\selftest.cpp
extern "C" __declspec(dllexport) int GThruster64SelfTestPcall(lua_State* L, int on)
{
    if (!Resolve(GetModuleHandleW(L"lua_shared.dll"))) return -1;
    g_newVm = NewVmOn();   // the test may come before Main has looked
    if (!on) { UnpatchPcall(); g_L = nullptr; return 0; }
    g_L = L;
    if (!g_newVm && !g_pcallAt && !PatchPcall(GetModuleHandleW(L"lua_shared.dll"))) return -1;
    g_tasks |= TaskTest | TaskInit;
    return 1;
}
extern "C" __declspec(dllexport) long long GThruster64PcallStats(long long* taskRuns) { *taskRuns = g_taskRuns.load(); return g_pcallCalls.load(); }

// ---- finding the client state -------------------------------------------------------

static const char* g_why = "";   // why ClientState found nothing (logged on change)

// The state the interface holds is the thread that runs Lua at the moment, which can be a coroutine: GMod gives every
// coroutine the same back-pointer and points the interface at the running one. The client state is their main thread.
// Called under ClientState's guard: the coroutine can end while it is read from the module's thread.
static lua_State* MainThreadOf(lua_State* L)
{
    if (g_newVm) return NewVmMainThread(L);
    const char* g = *reinterpret_cast<char**>(reinterpret_cast<char*>(L) + 0x10);
    return *reinterpret_cast<lua_State* const*>(g + 0xC8);   // global_State's main thread, as RelinkPass reads it
}

static lua_State* ClientState(void*& ifaceOut)
{
    ifaceOut = nullptr;
    static void* shared = nullptr;
    if (!shared) shared = p_CreateInterface("LUASHARED003", nullptr);
    if (!shared) { g_why = "LUASHARED003 not available"; return nullptr; }
    // ILuaShared vtable: dtor, Init, Shutdown, DumpStats, CreateLuaInterface,
    // CloseLuaInterface, GetLuaInterface(unsigned char state)  -> index 6
    using GetLuaInterface_t = void* (*)(void* self, unsigned char state);
    auto vt = *reinterpret_cast<void***>(shared);
    auto get = reinterpret_cast<GetLuaInterface_t>(vt[6]);
    void* iface = get(shared, 0 /* CLIENT */);
    if (!iface) { g_why = "no client Lua interface (main menu / loading)"; return nullptr; }
    ifaceOut = iface;
    // GMod appends a back-pointer to its ILuaBase after LuaJIT's lua_State. On x64 it
    // sits at +0x78 and the interface holds the state at +0x8 (measured on the running
    // game, Dec 2026 build). Scan around both so a layout shift doesn't break it.
    for (int off = 8; off <= 64; off += 8)
    {
        __try
        {
            auto L = *reinterpret_cast<lua_State**>(reinterpret_cast<char*>(iface) + off);
            if (!L) continue;
            if (*reinterpret_cast<void**>(reinterpret_cast<char*>(L) + 0x78) == iface) return MainThreadOf(L);
            for (int k = 0x40; k <= 0xA0; k += 8)
                if (*reinterpret_cast<void**>(reinterpret_cast<char*>(L) + k) == iface)
                {
                    Log("note: lua_State back-pointer found at +0x%x (expected +0x78)", k);
                    return MainThreadOf(L);
                }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    g_why = "client interface found but no lua_State matched";
    return nullptr;
}

// ---- Options ------------------------------------------------------------------------------
// gthruster-options.txt next to the module, "key=1" per line. Everything is off without it.
// Safe mode: the launcher found game binaries we have not tested (a GMod update) and started
// the game with GTHRUSTER64_SAFE_MODE=1. Every feature is then off and Main stops before it reads or changes anything
// of the game: the module only loads and logs. The same holds when the file switches nothing on.
static bool SafeMode()
{
    static int safe = -1;
    if (safe < 0)
    {
        wchar_t v[8] = {};
        safe = GetEnvironmentVariableW(L"GTHRUSTER64_SAFE_MODE", v, 8) && v[0] == L'1' ? 1 : 0;
    }
    return safe == 1;
}

// gthruster-options.txt, read once: the switches are fixed for the process (the launcher
// writes them before the game starts). Asking for a switch is a lookup in memory: some
// callers run on every Lua call (a disk read there cost ~15 ms per frame).
static std::atomic<bool> g_someSwitchOn{false};   // a line of the file gives a key another value than 0
static const std::unordered_map<std::string, char>* OptionsRead()
{
    static std::atomic<const std::unordered_map<std::string, char>*> cached{ nullptr };
    if (auto* m = cached.load(std::memory_order_acquire)) return m;
    if (!g_dir[0]) return nullptr;            // the module folder is not known yet: read later
    auto* m = new std::unordered_map<std::string, char>();
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%sgthruster-options.txt", g_dir);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"r") == 0 && f)
    {
        char line[256];
        while (fgets(line, sizeof line, f))
        {
            if (line[0] == '#') continue;
            char* eq = strchr(line, '=');
            if (!eq || eq == line) continue;
            (*m)[std::string(line, eq)] = eq[1];      // a later line wins, as before
        }
        for (const auto& [key, value] : *m)
            // two keys carry a value and switch nothing: the scale is a percentage, 100 by default, the method a name gfx_aa picks from
            if (value != '0' && key != "gfx_render_scale" && key != "gfx_aa_method") g_someSwitchOn.store(true, std::memory_order_relaxed);
        fclose(f);
    }
    const std::unordered_map<std::string, char>* expect = nullptr;
    if (!cached.compare_exchange_strong(expect, m)) { delete m; return expect; }
    return m;
}

// The one question a feature asks. Off in safe mode, without the file, and for a switch the
// file does not name, so "everything off" holds in each of those cases.
static bool OptionOn(const char* key)
{
    if (SafeMode()) return false;
    auto* m = OptionsRead();
    if (!m) return false;
    auto it = m->find(key);
    return it != m->end() && it->second == '1';
}

// False in safe mode and when the file switches nothing on: the module then installs nothing, the lua_pcall hook and the
// look for the client state included, which exist only for the features.
static bool AnySwitchOn()
{
    return !SafeMode() && OptionsRead() && g_someSwitchOn.load(std::memory_order_relaxed);
}

// For the tests: the average cost of asking for a switch (ns), and its value
extern "C" __declspec(dllexport) double GtOptionLookupNs(const char* key, int* on)
{
    LARGE_INTEGER q0, q1, fq; QueryPerformanceFrequency(&fq);
    int n = 0;
    QueryPerformanceCounter(&q0);
    for (int i = 0; i < 100000; i++) n += OptionOn(key) ? 1 : 0;
    QueryPerformanceCounter(&q1);
    if (on) *on = n ? 1 : 0;
    return double(q1.QuadPart - q0.QuadPart) * 1e9 / double(fq.QuadPart) / 100000.0;
}

// ---- Large-block allocator (bigalloc.h, docs/allocator.md) --------------------------------
// Option large_block_allocator=1. Installed once per process and never removed: the module
// is pinned, and a later instance of the module leaves the first one's hooks in place.
static bool g_bigAllocOn;

static const char* InstallBigAlloc()   // nullptr when installed, else why not
{
    HMODULE tier0 = GetModuleHandleW(L"tier0.dll");
    auto pp = tier0 ? reinterpret_cast<void***>(GetProcAddress(tier0, "g_pMemAlloc")) : nullptr;
    if (!pp || !*pp) return "tier0 g_pMemAlloc not found";
    // The functions this replaces must be the ones it was written for (tier0, Dec 2026).
    static const unsigned char allocCode[] = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x56, 0x48, 0x83, 0xEC, 0x20 };
    static const unsigned char freeCode[] = { 0x4C, 0x8B, 0xC2, 0x4C, 0x8B, 0xC9, 0x48, 0x85, 0xD2 };
    static const unsigned char sizeCode[] = { 0x4C, 0x8B, 0xC1, 0x48, 0x85, 0xD2 };
    auto vt = *reinterpret_cast<unsigned char***>(*pp);
    if (!InModule(vt, L"tier0.dll")) return "allocator vtable is not in tier0";
    for (int i : { 0, 2, 4, 8 }) if (!InModule(vt[i], L"tier0.dll")) return "allocator functions are not in tier0 (already replaced?)";
    if (memcmp(vt[0], allocCode, sizeof allocCode) || memcmp(vt[4], freeCode, sizeof freeCode) || memcmp(vt[8], sizeCode, sizeof sizeCode))
        return "tier0 allocator code differs from the known build";
    wchar_t name[96];
    swprintf_s(name, L"Local\\gThrusterBigAlloc-%lu", GetCurrentProcessId());
    HANDLE mark = CreateEventW(nullptr, TRUE, FALSE, name);
    if (!mark) return "could not create the process marker";
    if (GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(mark); return "already installed by an earlier instance"; }
    HMODULE pinned;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(&InstallBigAlloc), &pinned)) { CloseHandle(mark); return "could not pin the module"; }
    if (!bigalloc::Install(*pp)) { CloseHandle(mark); return "install refused (address space or vtable layout)"; }
    g_bigAllocOn = true;
    return nullptr;
}

static void LogBigAlloc()
{
    if (!g_bigAllocOn) return;
    auto t = bigalloc::Stats();
    // A block given back to Windows at its free and committed again at the next allocation of its size is the costly path
    // (docs/allocator.md): the two counts of the last 30 s show whether it runs in play.
    static uint64_t recommits, decommits;
    Log("large blocks: %llu served, %llu MB live, %llu MB kept unused, %llu MB given back, %llu fallbacks; in 30 s %llu given back at their free, %llu committed again", t.allocs,
        t.liveBytes >> 20, t.warmBytes >> 20, t.coldBytes >> 20, t.fallbacks, t.decommits - decommits, t.recommits - recommits);
    recommits = t.recommits; decommits = t.decommits;
}

// The memory line (memstat.h), written by the module's own thread.
static void LogMemory(const char* why, bool luaKnown)
{
    static memstat::VideoMemoryReader video;
    memstat::OwnPools own;
    // looked up by name: a renderer of an older version does not have it
    if (const HMODULE renderer = GetModuleHandleW(L"g64render.dll"))
        if (const auto pools = reinterpret_cast<void (*)(sa12::MemoryPools*)>(GetProcAddress(renderer, "Sa12MemoryPools"))) pools(&own.renderer);
    if (g_bigAllocOn)
    {
        const bigalloc::Totals t = bigalloc::Stats();
        own.largeBlocksLive = t.liveBytes;
        own.largeBlocksKept = t.warmBytes;
    }
    char line[512];
    memstat::Describe(line, sizeof line, why, luaKnown, memstat::g_luaBytes.load(std::memory_order_relaxed), video.Read(own.renderer.adapterLuid), own);
    Log("%s", line);
}

extern "C" __declspec(dllexport) const char* GThruster64SelfTestBigAlloc() { return InstallBigAlloc(); }

// ---- "Not on disk" cache for file lookups (lookupcache.h, docs/filesystem.md) -------------
// Option lookup_cache=1. Swaps four entries of the file system's vtable (filesystem_stdio
// B37E8): FS_fopen and FS_stat answer from the cache, RenameFile and CreateDirHierarchy
// drop it. Covers everything under the folder that holds the game's folder (so mounted
// games next to it are included).
struct LookupSlot { unsigned slotRva, targetRva; void* hook; void** orig; void** slot; };
static LookupSlot g_lookupSlots[] = {
    { 0xB3BD0, 0x28C50, reinterpret_cast<void*>(&lookupcache::HookFopen), reinterpret_cast<void**>(&lookupcache::g_origFopen), nullptr },
    { 0xB3C38, 0x29A20, reinterpret_cast<void*>(&lookupcache::HookStat), reinterpret_cast<void**>(&lookupcache::g_origStat), nullptr },
    { 0xB3868, 0x227F0, reinterpret_cast<void*>(&lookupcache::HookRename), reinterpret_cast<void**>(&lookupcache::g_origRename), nullptr },
    { 0xB3870, 0x13FB0, reinterpret_cast<void*>(&lookupcache::HookMkdir), reinterpret_cast<void**>(&lookupcache::g_origMkdir), nullptr },
};
static bool g_lookupOn;

static const char* InstallLookupCache()
{
    auto fs = StockModule(L"filesystem_stdio.dll");
    if (!fs) return WhyNoStock(L"filesystem_stdio.dll", "our own filesystem_stdio.dll is in use, the fix is for the game's own", "filesystem_stdio.dll not loaded");
    for (auto& s : g_lookupSlots)
        if (*reinterpret_cast<void**>(fs + s.slotRva) != fs + s.targetRva) return "file system differs from the known build (or is already hooked)";
    char path[MAX_PATH];
    if (!GetModuleFileNameA(reinterpret_cast<HMODULE>(fs), path, MAX_PATH)) return "no module path";
    for (int up = 0; up < 4; up++)   // from .../common/GarrysMod/bin/win64/filesystem_stdio.dll up to .../common
    {
        char* slash = strrchr(path, '\\');
        if (!slash) return "unexpected install path";
        *slash = 0;
    }
    lookupcache::SetRoot(path);
    DWORD old;
    if (!VirtualProtect(fs + 0xB37E8, 0x460, PAGE_READWRITE, &old)) return "could not unprotect the vtable";
    for (auto& s : g_lookupSlots) *s.orig = fs + s.targetRva;
    // the two that drop the cache first, so no answer is given before they are in place
    for (int i = 3; i >= 0; i--)
    {
        g_lookupSlots[i].slot = reinterpret_cast<void**>(fs + g_lookupSlots[i].slotRva);
        InterlockedExchangePointer(g_lookupSlots[i].slot, g_lookupSlots[i].hook);
    }
    VirtualProtect(fs + 0xB37E8, 0x460, old, &old);
    g_lookupOn = true;
    Log("lookup cache: on, root %s", path);
    return nullptr;
}

static void RemoveLookupCache()   // at hand-over to a newer instance
{
    if (!g_lookupOn) return;
    auto fs = StockModule(L"filesystem_stdio.dll");
    DWORD old;
    if (!fs || !VirtualProtect(fs + 0xB37E8, 0x460, PAGE_READWRITE, &old)) return;
    for (auto& s : g_lookupSlots)
        if (*s.slot == s.hook) InterlockedExchangePointer(s.slot, *s.orig);
    VirtualProtect(fs + 0xB37E8, 0x460, old, &old);
    g_lookupOn = false;
}

static void LogLookupCache()
{
    if (!g_lookupOn) return;
    static uint64_t lastAsked, lastAbsent, lastList;
    uint64_t asked = lookupcache::g_asked, absent = lookupcache::g_absent, listings = lookupcache::g_listings;
    Log("lookup cache (30 s): %llu disk probes asked, %llu answered 'not there' without a system call, %llu folder listings, %llu not eligible and %llu full drops in total",
        asked - lastAsked, absent - lastAbsent, listings - lastList, lookupcache::g_bypassed.load(), lookupcache::g_dropped.load());
    lastAsked = asked; lastAbsent = absent; lastList = listings;
}

// ---- Loads: a living window, read-ahead, and a summary (loadscreen.h, readahead.h) --------
// Options loading_responsive=1 and loading_readahead=1. Installed from this module's own
// thread as soon as the engine is up, so the first load is covered: pointer swaps only.
// The summary after each load is written with either switch on.
static bool g_loadOn, g_readAheadOn, g_packCacheOn;

// engine_load (engine/load.h, docs/engine-load.md): the BSP lumps of a map read ahead on the core's workers and answered from memory.
static bool g_engineLoadOn;

// load_frames (engine/loadframes.h, docs/engine-load.md 2.5): the loops of the engine that ran seconds with no point of the load
// screen get one per item, by a tick in front of the call each makes (engine/ticksite.h).
static ticksite::Patches g_loadSites;
static void LoadSiteTick(ticksite::Site* site)
{
    site->reached++;
    loadscreen::TickPoint();
}
// The calls are rewritten on the game thread, from a Lua call it makes while no load runs: the loops that hold them run only
// inside a load, on this thread, so none of the calls is being executed while its bytes change. InstallLoadingOnce, on the
// module's own thread, only asks for it (g_loadFramesWanted).
static bool (*g_inMainThread)();   // tier0's ThreadInMainThread
static void InstallLoadFrames()
{
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    if (!g_inMainThread() || en[loadscreen::RvaLoading]) return;   // asked again at a later call
    g_loadFramesWanted.store(false, std::memory_order_relaxed);
    const char* why = g_loadSites.Apply(en, loadsites::Sites, loadsites::SiteCount, LoadSiteTick);
    Log("load frames: %s%s", why ? "the calls of the long loops stay as they are: " : "a frame is drawn in front of each item of the long loops (static props, displacements, cubemaps)", why ? why : "");
}
static void (*g_afterOnMap)(const char*);
static void (*g_afterOnEnd)(bool);

static void InstallEngineLoad(unsigned char* en, bool (*mainThread)())
{
    if (!OptionOn("engine_load")) return;
    const G64Core* core = load::LoadCore(g_dir);
    wchar_t maps[MAX_PATH];
    wcscpy_s(maps, g_dir);                                           // the game's maps folder, from this module's folder
    if (auto p = wcsrchr(maps, L'\\')) *p = 0;
    if (auto p = wcsrchr(maps, L'\\')) p[1] = 0;
    wcscat_s(maps, L"garrysmod\\maps\\");
    const char* why = core ? load::Install(en, *core, mainThread, maps) : "gthruster64_core.dll is missing or too old";
    if (why) { Log("engine load: not installed: %s", why); return; }
    g_engineLoadOn = true;
    g_afterOnMap = loadscreen::g_onMap;
    g_afterOnEnd = loadscreen::g_onEnd;
    loadscreen::g_onMap = [](const char* map)
    {
        if (g_tm && map) strncpy_s(const_cast<char*>(g_tm->header.map), sizeof g_tm->header.map, map, _TRUNCATE);   // the overlay's and the benchmark's map
        if (g_afterOnMap) g_afterOnMap(map);
        load::OnMap(map);
    };
    loadscreen::g_onEnd = [](bool complete) { load::OnEnd(complete); if (g_afterOnEnd) g_afterOnEnd(complete); };
    // The material pass, the long steps, the game nodes and the bar's value come from the load layer too.
    loadscreen::g_skipUncache = load::SearchPathsUnchanged;
    loadscreen::g_onStepDone = load::OnStep;
    loadscreen::g_onTick = load::Pump;
    loadbar::g_bar.onPlan = [](const loadbar::Plan& plan)
    {
        std::vector<uint64_t> keys;
        std::vector<float> ends;
        for (const loadbar::Mark& m : plan.marks) { keys.push_back(m.key); ends.push_back(m.ms); }
        load::JourneyPlan(keys.data(), ends.data(), keys.size(), plan.total);
    };
    loadbar::g_bar.onStep = load::JourneyReached;
    loadbar::g_bar.progress = load::JourneyProgress;
    Log("engine load: lumps of loose maps are read ahead and unpacked on worker threads; model, material and texture files are read ahead; static prop light lists are prepared; "
        "materials are kept when the search paths did not change; the loading bar follows the load graph");
}

// lua_files_ahead (engine/luafiles.h): the server's Lua files in the client's cache read ahead while the map loads. It follows the steps
// and the end of a load, after what engine_load does at them.
static luafiles::Reader g_luaFiles;
static void (*g_stepDoneBeforeLuaFiles)(const char*, double);
static void (*g_endBeforeLuaFiles)(bool);
static bool g_luaFilesOn;

static void InstallLuaFiles(unsigned char* en)
{
    if (!OptionOn("lua_files_ahead")) return;
    const auto* const signon = reinterpret_cast<const int*>(en + loadscreen::RvaSignon);
    if (const char* why = g_luaFiles.Install(reinterpret_cast<HMODULE>(en), signon, Log)) { Log("Lua files ahead: not installed: %s", why); return; }
    g_luaFilesOn = true;
    g_stepDoneBeforeLuaFiles = loadscreen::g_onStepDone;
    g_endBeforeLuaFiles = loadscreen::g_onEnd;
    loadscreen::g_onStepDone = [](const char* name, double ms)
    {
        if (g_stepDoneBeforeLuaFiles) g_stepDoneBeforeLuaFiles(name, ms);
        g_luaFiles.Step();
    };
    loadscreen::g_onEnd = [](bool complete)
    {
        if (g_endBeforeLuaFiles) g_endBeforeLuaFiles(complete);
        g_luaFiles.End();
    };
    Log("Lua files ahead: on, the server's Lua files in the cache are read on other threads while the map loads");
}

// Our own filesystem_stdio.dll answers a lookup of a name that is not in a folder from memory (fs/dir_cache.h), from the moment
// it is loaded. fs_lookup_cache is its switch, applied as soon as that DLL is there; in safe mode the DLL is left as it is.
static const g64fs::LookupCache* g_fsLookups;

static void ApplyFsLookupCacheOnce()   // the module's thread
{
    static bool done;
    if (done || SafeMode()) return;
    const HMODULE fs = GetModuleHandleW(L"filesystem_stdio.dll");
    if (!fs) return;   // asked again
    done = true;
    const auto create = GetProcAddress(fs, "G64TestedBuilds") ? reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(fs, "CreateInterface")) : nullptr;
    const auto cache = create ? static_cast<const g64fs::LookupCache*>(create(g64fs::kLookupCacheName, nullptr)) : nullptr;
    if (!cache || cache->size < sizeof(g64fs::LookupCache)) return;
    const bool on = OptionOn("fs_lookup_cache");
    cache->setEnabled(on);
    g_fsLookups = cache;
    Log("file system lookups: a name that is not in a folder is %s (fs_lookup_cache=%d)", on ? "answered from memory" : "asked of Windows every time", on);
}

// What our own DLLs are told and asked at a map load.
//
// datacache.dll gets its map-load mode on a server join too. The engine calls IMDLCache::BeginMapLoad only for a map it loads as
// the server (CHostState::FrameUpdate), so on a join the cache handed PrecacheLighting no mesh that was still being built, and the
// static props stayed unlit through the load (proprelight.h counts them). The mode ends with the engine's own EndMapLoad in
// CL_FullyConnected, which comes on a join as well; a load that ends before that is ended here. The cache ignores a begin while
// the mode is on. The game's own datacache.dll is left to the engine.
//
// filesystem_stdio.dll's lookup counts, running since the game started, are logged when a load ends.
constexpr size_t SlotBeginMapLoad = 0x110, SlotEndMapLoad = 0x118;   // IMDLCache (docs/gmod-datacache.md 2.2)
static void* g_ownModelCache;
static bool g_ownDllLoadCalls;       // the two callbacks below are in the load screen's chain
static void (*g_beginBeforeOwnDlls)();
static void (*g_endBeforeOwnDlls)(bool);

static void InstallOwnDllLoadCalls()
{
    const HMODULE module = GetModuleHandleW(L"datacache.dll");
    const auto create = module && !StockModule(L"datacache.dll") ? reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(module, "CreateInterface")) : nullptr;
    g_ownModelCache = create ? create("MDLCache004", nullptr) : nullptr;
    if (!g_ownModelCache && !g_fsLookups) return;
    g_ownDllLoadCalls = true;
    g_beginBeforeOwnDlls = loadscreen::g_onBegin;
    g_endBeforeOwnDlls = loadscreen::g_onEnd;
    loadscreen::g_onBegin = []
    {
        if (g_beginBeforeOwnDlls) g_beginBeforeOwnDlls();
        if (g_ownModelCache) modelrefresh::VCall<void>(g_ownModelCache, SlotBeginMapLoad);
    };
    loadscreen::g_onEnd = [](bool complete)
    {
        if (g_endBeforeOwnDlls) g_endBeforeOwnDlls(complete);
        if (g_ownModelCache && !complete) modelrefresh::VCall<void>(g_ownModelCache, SlotEndMapLoad);
        if (!g_fsLookups) return;
        g64fs::LookupCacheStats lookups{};
        g_fsLookups->stats(&lookups);
        Log("file system lookups: %llu answered from memory, %llu left to Windows, %llu folder reads, %u folders open",
            static_cast<unsigned long long>(lookups.answered), static_cast<unsigned long long>(lookups.asked),
            static_cast<unsigned long long>(lookups.folderReads), lookups.folders);
    };
    if (g_ownModelCache) Log("loading: our model cache is told when a map load begins, also on a server join");
}

// Our materialsystem.dll, for the loading screen's hooks: its IMaterialSystem, the vtable of its material class (taken from its first
// material) and its load point. False until it has a material.
struct OwnMaterialSystem
{
    void* materials = nullptr;
    void** materialVtable = nullptr;
    void (*setLoadPoint)(void (*point)()) = nullptr;
};
static g64ms::IG64MaterialSystem* g_ownMaterialExt = nullptr;
static void SetOwnLoadPoint(void (*point)()) { if (g_ownMaterialExt) g_ownMaterialExt->SetLoadPoint(point); }

static bool FindOwnMaterialSystem(OwnMaterialSystem& own)
{
    const HMODULE module = GetModuleHandleW(L"materialsystem.dll");
    const auto create = module ? reinterpret_cast<void* (*)(const char*, int*)>(GetProcAddress(module, "CreateInterface")) : nullptr;
    if (!create) return false;
    void* const materials = create("VMaterialSystem080", nullptr);
    auto* const ext = static_cast<g64ms::IG64MaterialSystem*>(create(g64ms::kMaterialExtensionName, nullptr));
    if (!materials || !ext) return false;
    // IMaterialSystem slots 73 FirstMaterial, 75 InvalidMaterial, 76 GetMaterial
    const unsigned short first = loadscreen::Virt<unsigned short (*)(void*)>(materials, 73 * 8)(materials);
    if (first == loadscreen::Virt<unsigned short (*)(void*)>(materials, 75 * 8)(materials)) return false;
    void* const material = loadscreen::Virt<void* (*)(void*, unsigned short)>(materials, 76 * 8)(materials, first);
    if (!material) return false;
    g_ownMaterialExt = ext;
    own.materials = materials;
    own.materialVtable = *static_cast<void***>(material);
    own.setLoadPoint = &SetOwnLoadPoint;
    return true;
}

static void InstallLoadingOnce()
{
    static bool tried;
    const bool responsive = OptionOn("loading_responsive"), ahead = OptionOn("loading_readahead"), packs = OptionOn("pack_cache"),
               bar = OptionOn("loading_bar");
    if (tried || (!responsive && !ahead && !packs && !bar)) return;
    auto en = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"engine.dll"));
    auto ms = StockModule(L"materialsystem.dll");
    auto lua = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"lua_shared.dll"));
    auto fs = StockModule(L"filesystem_stdio.dll");
    HMODULE t0 = GetModuleHandleW(L"tier0.dll");
    if (!en || !lua || !t0 || !GetModuleHandleW(L"materialsystem.dll") || !GetModuleHandleW(L"filesystem_stdio.dll")) return;   // not started up yet: asked again
    // With our own material system the loading screen hooks its vtables (loadscreen::InstallOwn): it needs a material to find the
    // material class's vtable, so it waits for the first one.
    OwnMaterialSystem own{};
    if (!ms && !FindOwnMaterialSystem(own)) return;   // asked again
    tried = true;
    // The pack cache and the read-ahead patch the stock file system at its known offsets; ours reads ahead on its own.
    if (!fs && (packs || ahead)) Log("loading: pack cache and read-ahead not installed: the file system in use is our own");
    if (packs && fs)                                                 // a map's compressed files unpacked ahead and kept (packcache.h)
    {
        packcache::g_log = Log;
        const char* why = packcache::Install(fs);
        g_packCacheOn = !why;
        Log("loading: pack cache %s%s", why ? "not installed: " : "on", why ? why : "");
    }
    if (!responsive && !ahead && !bar) return;
    auto mainThread = reinterpret_cast<bool (*)()>(GetProcAddress(t0, "ThreadInMainThread"));
    if (!mainThread) { Log("loading: not installed: tier0 ThreadInMainThread not found"); return; }
    loadscreen::g_log = Log;
    loadscreen::g_responsive = responsive;
    loadscreen::g_frames = responsive && OptionOn("load_frames");
    loadbar::g_log = Log;                                            // the bar by the time of the map's last load (loadbar.h)
    swprintf_s(loadbar::g_dir, L"%sloadbar\\", g_dir);
    loadprof::g_log = Log;                                           // what each long step ran (loadprof.h)
    loadscreen::g_onBegin = loadprof::Begin;
    loadscreen::g_onStep = [](int id) { loadprof::g_step = id; };
    loadscreen::g_onSteps = [](const loadscreen::Step (&top)[5])
    {
        loadprof::Step s[loadprof::Steps]{};
        for (int i = 0; i < 5; i++) { s[i].ms = top[i].ms; s[i].id = top[i].id; strncpy_s(s[i].name, top[i].name, _TRUNCATE); }
        loadprof::End(s);
        static uint32_t counted[ticksite::MaxSites];
        for (size_t i = 0; i < g_loadSites.Count(); i++)
        {
            Log("load frames: %s: %u points reached", g_loadSites.Spec(i).name, g_loadSites.Reached(i) - counted[i]);
            counted[i] = g_loadSites.Reached(i);
        }
    };
    if (ahead && fs)
    {
        readahead::g_log = Log;
        swprintf_s(readahead::g_dir, L"%sreadahead\\", g_dir);
        wcscpy_s(readahead::g_maps, g_dir);                          // <game>\gthruster64\ -> <game>\garrysmod\maps\ (folders)
        if (auto p = wcsrchr(readahead::g_maps, L'\\')) *p = 0;
        if (auto p = wcsrchr(readahead::g_maps, L'\\')) p[1] = 0;
        wcscat_s(readahead::g_maps, L"garrysmod\\maps\\");
        if (const char* why = readahead::Install(fs)) Log("loading: read-ahead not installed: %s", why);
        else
        {
            g_readAheadOn = true;
            loadscreen::g_onMap = readahead::Start;
            loadscreen::g_onEnd = readahead::End;
        }
    }
    void* const stockLog = reinterpret_cast<void*>(GetProcAddress(t0, "COM_TimestampedLog"));
    if (const char* why = ms ? loadscreen::Install(en, ms, lua, stockLog, mainThread)
                             : loadscreen::InstallOwn(en, own.materials, own.materialVtable, lua, stockLog, mainThread, own.setLoadPoint))
    {
        Log("loading: not installed: %s", why);
        if (g_readAheadOn) { readahead::Remove(); g_readAheadOn = false; }
        return;
    }
    g_loadOn = true;
    if (responsive)
    {
        const char* why = loadcommands::Install(en, [] { return loadscreen::g_pacer.InFrame(); });
        Log("loading: console commands from other programs %s%s", why ? "are not held back during a load: " : "wait for the end of a load step, as in stock", why ? why : "");
    }
    g_inMainThread = mainThread;
    g_loadFramesWanted.store(loadscreen::g_frames, std::memory_order_release);
    InstallEngineLoad(en, mainThread);
    InstallLuaFiles(en);
    InstallOwnDllLoadCalls();
    loadbar::g_wanted = bar;                                         // once GameUI.dll is there
    Log("loading: window kept alive %s%s, read-ahead %s%s", responsive ? "on" : "off", loadscreen::g_frames ? " (frames 40 to 60 ms apart)" : "",
        g_readAheadOn ? "on" : "off", ms ? "" : " (our material system)");
}

static void RemoveLoading()   // at hand-over to a newer instance
{
    if (g_ownDllLoadCalls)
    {
        loadscreen::g_onBegin = g_beginBeforeOwnDlls;
        loadscreen::g_onEnd = g_endBeforeOwnDlls;
        g_ownDllLoadCalls = false;
    }
    if (g_luaFilesOn)
    {
        loadscreen::g_onStepDone = g_stepDoneBeforeLuaFiles;
        loadscreen::g_onEnd = g_endBeforeLuaFiles;
        g_luaFiles.Remove();
        g_luaFilesOn = false;
    }
    if (g_engineLoadOn)
    {
        loadscreen::g_skipUncache = nullptr;
        loadscreen::g_onStepDone = nullptr;
        loadscreen::g_onTick = nullptr;
        loadbar::g_bar.onPlan = nullptr;
        loadbar::g_bar.onStep = nullptr;
        loadbar::g_bar.progress = nullptr;
        load::Remove();
    }
    g_engineLoadOn = false;
    loadcommands::Remove();
    if (loadcommands::g_timer)                                       // its function has still to run
    {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&LoadSiteTick), &self);
    }
    g_loadFramesWanted.store(false, std::memory_order_relaxed);
    if (g_loadSites.Count()) {
        if (!loadscreen::Loading()) {
            g_loadSites.Revert();
        } else {
            // Under a running load the patched calls stay and do nothing once the hooks are gone (TickPoint): they still
            // reach LoadSiteTick, so this module stays loaded for the rest of the process.
            HMODULE self = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                               reinterpret_cast<LPCWSTR>(&LoadSiteTick), &self);
            Log("load frames: the calls of the long loops stay patched under the running load; the module is pinned");
        }
    }
    if (g_loadOn) loadscreen::Remove();
    if (g_readAheadOn) readahead::Remove();
    if (g_packCacheOn) packcache::Remove();
    g_loadOn = g_readAheadOn = g_packCacheOn = false;
}

// ---- Fatal engine errors in the log (engine/errorlog.h) ------------------------------------
static errorlog::Tier0 g_errorTier0;
static bool InstallErrorLogOnce()   // false: asked again (tier0 is not loaded, or the engine has not set its own function yet)
{
    static bool done;
    HMODULE t0 = done ? nullptr : GetModuleHandleW(L"tier0.dll");
    if (!t0) return done;
    g_errorTier0 = { reinterpret_cast<errorlog::SpewFn (*)()>(GetProcAddress(t0, "GetSpewOutputFunc")),
                     reinterpret_cast<void (*)(errorlog::SpewFn)>(GetProcAddress(t0, "SpewOutputFunc")) };
    if (!g_errorTier0.get || !g_errorTier0.set) { done = true; g_errorTier0 = {}; return true; }
    done = errorlog::Install(g_errorTier0, [](errorlog::SpewFn now) { return InModule(reinterpret_cast<void*>(now), L"engine.dll"); },
                             [](const char* text, int length)
    {
        Log("fatal engine error: %.*s", length, text);
        if (const G64Core* c = g_core.load(std::memory_order_acquire)) c->LogFlush();
    });
    return done;
}
static void RemoveErrorLog()   // at hand-over to a newer instance
{
    if (g_errorTier0.get) errorlog::Remove(g_errorTier0);
}

// ---- Image files that become materials (imgresize.h) --------------------------------------
// Option image_resize=1. resources.dll comes with the client; asked again until it is there.
static bool g_imgResizeOn;
static void InstallImageResizeOnce()
{
    static bool tried;
    if (tried || !OptionOn("image_resize")) return;
    auto r = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"resources.dll"));
    if (!r) return;
    tried = true;
    const char* why = imgresize::Install(r);
    g_imgResizeOn = !why;
    Log("image resize: %s%s", why ? "not installed: " : "on", why ? why : "");
}
static void RemoveImageResize()   // at hand-over to a newer instance
{
    if (g_imgResizeOn) imgresize::Remove();
    g_imgResizeOn = false;
}
static void LogImageResize()
{
    static uint64_t lastPasses, lastTicks, lastLeft;
    const uint64_t passes = imgresize::g_passes, ticks = imgresize::g_ticks, left = imgresize::g_left;
    if (!g_imgResizeOn || (passes == lastPasses && left == lastLeft)) return;
    LARGE_INTEGER q; QueryPerformanceFrequency(&q);
    Log("image resize (30 s): %llu passes in %.1f ms, %llu left to the game", passes - lastPasses, static_cast<double>(ticks - lastTicks) * 1000.0 / static_cast<double>(q.QuadPart), left - lastLeft);
    lastPasses = passes; lastTicks = ticks; lastLeft = left;
}

// ---- Decoded pictures kept on disk (pictures.h) ------------------------------------------
// Option picture_store=1. After InstallImageResizeOnce, for the same resources.dll.
static bool g_picturesOn;
static void InstallPicturesOnce()
{
    static bool tried;
    if (tried || !OptionOn("picture_store")) return;
    auto r = reinterpret_cast<unsigned char*>(GetModuleHandleW(L"resources.dll"));
    if (!r) return;
    tried = true;
    const char* why = pictures::Install(r, std::wstring(g_dir) + L"pictures\\");
    g_picturesOn = !why;
    Log("picture store: %s%s", why ? "not installed: " : "on", why ? why : "");
}
static void RemovePictures()   // at hand-over to a newer instance
{
    if (!g_picturesOn) return;
    if (const char* why = pictures::Remove()) Log("picture store: not taken back: %s", why);
    g_picturesOn = false;
}
static void LogPictures()
{
    static uint64_t lastStored, lastStoredTicks, lastMade, lastMadeTicks, lastFast, lastKept;
    const pictures::Statistics& s = pictures::g_statistics;
    const uint64_t stored = s.stored, storedTicks = s.storedTicks, made = s.made, madeTicks = s.madeTicks, fast = s.fastPng + s.fastJpeg, kept = s.kept;
    if (!g_picturesOn || (stored == lastStored && made == lastMade)) return;
    const picturestore::Store::Contents contents = pictures::g_store->Count();
    Log("picture store (30 s): %llu pictures from the disk in %.1f ms, %llu made in %.1f ms (%llu by the fast PNG and JPEG decoders), %llu handed over; it holds %zu, %.0f MB%s",
        stored - lastStored, pictures::Milliseconds(storedTicks - lastStoredTicks), made - lastMade, pictures::Milliseconds(madeTicks - lastMadeTicks), fast - lastFast,
        kept - lastKept, contents.pictures, static_cast<double>(contents.bytes) / 1048576.0, pictures::g_store->Ready() ? "" : " (off: not on a solid-state disk)");
    lastStored = stored; lastStoredTicks = storedTicks; lastMade = made; lastMadeTicks = madeTicks; lastFast = fast; lastKept = kept;
}

// ---- console banner ---------------------------------------------------------------------
// Printed in the game's console once per map load, through tier0's coloured print, so the
// player can see that the module is active and which parts are switched on. Game thread.
static void ConsoleBanner()
{
    struct Rgba { unsigned char r, g, b, a; };
    HMODULE t0 = GetModuleHandleW(L"tier0.dll");
    auto print = t0 ? reinterpret_cast<void (*)(const Rgba&, const char*, ...)>(GetProcAddress(t0, "?ConColorMsg@@YAXAEBVColor@@PEBDZZ")) : nullptr;
    if (!print) return;
    const Rgba flame = { 255, 138, 30, 255 }, ember = { 255, 196, 90, 255 }, on = { 110, 230, 120, 255 },
               off = { 120, 120, 120, 255 }, text = { 225, 225, 225, 255 }, dim = { 150, 150, 150, 255 };
    static const char* const art[] = {
R"(        _____ _                    _             __   _  _)",
R"(   __ _|_   _| |__  _ __ _   _ ___| |_ ___ _ __ / /_ | || |)",
R"(  / _` | | | | '_ \| '__| | | / __| __/ _ \ '__| '_ \| || |_)",
R"( | (_| | | | | | | | |  | |_| \__ \ ||  __/ |  | (_) |__   _|)",
R"(  \__, | |_| |_| |_|_|   \__,_|___/\__\___|_|   \___/   |_|)",
R"(  |___/)",
    };
    print(dim, "\n");
    for (size_t i = 0; i < sizeof art / sizeof *art; i++) print(i < 3 ? flame : ember, "%s\n", art[i]);
    print(dim, "  ------------------------------------------------------------\n");
    print(text, "   native performance module: ");
    print(on, "active\n");
    // ON: switched on and not failed. The pool and the model reads are applied once a map
    // has a client Lua state, so at the menu they show ON while still to come; a failure
    // to apply them turns them off here and is logged.
    // The patches of a GMod module are left out while ours is in its place: they fit the stock file only, and ours does their work.
    struct Row { bool active; const char* name; const char* what; bool replaced = false; };
    const auto ours = [](const wchar_t* module) { return GetModuleHandleW(module) && !StockModule(module); };
    // Our materialsystem.dll draws through g64render.dll, which is Direct3D 12 only; the game's own draws with Direct3D 12
    // when the shader API under it is ours.
    const bool ourMaterialSystem = ours(L"materialsystem.dll"), ourFileSystem = ours(L"filesystem_stdio.dll");
    const Row rows[] = {
        { g_newVm,                "LuaJIT 2.1 VM",           "GMod's Lua on the new JIT" },
        { g_sa12On || ourMaterialSystem, "DirectX 12 renderer", "the game draws with Direct3D 12" },
        { ourMaterialSystem,         "material system",       "our own: render thread, material lookup, texture streaming" },
        { ourFileSystem,             "file system",           "our own: addon and map files found by index" },
        { ours(L"datacache.dll"),    "model cache",           "our own: model files loaded and kept" },
        { ours(L"studiorender.dll"), "model renderer",        "our own: models drawn from their GPU buffers" },
        { g_qmsSite != nullptr,   "render thread",           "draw calls on the engine's render thread", ourMaterialSystem },
        { g_poolGrown || (OptionOn("worker_pool") && !g_poolFailed), "worker pool",             "more job threads for the cores you have" },
        { g_bonesAt != nullptr,   "threaded bones",          "bone setup on worker threads" },
        { g_ikGuardAt != nullptr, "IK lock check",           "bad IK data of a model cannot crash bone setup" },
        { g_dispShadowAt != nullptr, "displacement shadows", "shadow vertex step rewritten" },
        { g_modelRefreshAt != nullptr, "model refresh", "addon mounts reload only the entities that need it" },
        { g_glyphLookupAt != nullptr, "glyph lookups", "cached text characters answered inline" },
        { g_textDrawOn, "text drawing", "fewer draw calls per string" },
        { g_fontCacheOn, "font cache", "a new font does not have all text drawn again" },
        { g_lightCacheAt != nullptr, "light cache", "static lighting skips lights out of view" },
        { g_lightStylesAt != nullptr, "light styles", "lookups visit only lights with a style" },
        { lightmarks::g_walkPatch.Installed(), "light marks", "dynamic lights find their surfaces in fewer steps" },
        { lightblocks::g_lightPatch.Installed(), "light blocks", "dynamic lights are added to four texels at a time" },
        { lightmapteam::g_makePatch.Installed(), "light blocks team", "lightmaps of large updates are made on several threads" },
        { depthfill::g_patch.Installed(), "depth fill", "the world's depth mesh is written with fewer memory accesses" },
        { treewalks::Installed(), "tree walks", "world lists and water in view found in fewer steps" },
        { leafsystem::Installed(), "leaf system", "entities are put into the map's leaves in less time" },
        { shadowcut::Installed(), "terrain shadow cut", "shadows are cut against terrain by several threads" },
        { g_fullBatchesAt != nullptr, "full batches", "world and decals drawn in full, however many" },
        { g_propDrawAt != nullptr, "static props", "hidden props cost nothing, the others less" },
        { g_physSqrtAt != nullptr, "physics inverse sqrt", "IVP inverse sqrt, same bits, no stall" },
        { packets::g_copyPatch.Installed() || packets::g_carryPatch.Installed() || deltamerge::g_patch.Installed() || packetreader::g_mergePatch.Installed() || baselinecopy::g_copyPatch.Installed() || interptime::g_timePatch.Installed() || weaponfields::g_readPatch.Installed(),
          "server updates", "less repeated work per packet and entity" },
        { g_matCacheAt != nullptr, "material lookup",       "found names skip the string work", ourMaterialSystem },
        { entsfind::Installed(), "entity searches", "entities fetched ahead, class names kept" },
        { g_entsGetAllAt != nullptr, "ents.GetAll", "entity table built without the push chain" },
        { g_traceResultAt != nullptr, "trace results", "util.Trace* result tables filled directly" },
        { g_luaCallsOn > 0, "Lua C calls", "arguments and fields read in fewer steps" },
        { g_bigAllocOn,           "large-block allocator",   "faster big memory blocks" },
        { g_lookupOn,             "file lookup cache",       "skips failed disk lookups", ourFileSystem },
        { g_texCall != nullptr,   "low-res-first textures",  "small mips at load", ourMaterialSystem },
        { g_meshStageOn,          "staged model build",      "vertex fill outside GPU memory", ourMaterialSystem },
        { g_loadOn && loadscreen::g_responsive, "responsive loading", "loading screen keeps moving" },
        { g_readAheadOn,          "load read-ahead",         "files read before the load needs them", ourFileSystem || ourMaterialSystem },
        { g_imgResizeOn,          "image resize",            "picture files scaled on several threads" },
        { true,                   "power throttling opt-out", "full clock speed" },
        { ProfilerWanted(),       "hitch report",            "gthruster64-dll.log" },
    };
    int active = 0, shown = 0;
    for (const Row& r : rows)
    {
        if (r.replaced) continue;
        shown++;
        print(r.active ? on : off, r.active ? "   [ ON  ] " : "   [ off ] ");
        print(r.active ? text : off, "%-26s", r.name);
        print(dim, "%s\n", r.what);
        active += r.active;
    }
    print(dim, "  ------------------------------------------------------------\n");
    print(ember, "   %d of %d parts active", active, shown);
    print(dim, "   (gthruster-options.txt switches them)\n\n");
}

// ---- Video settings labels with the D3D12 renderer ---------------------------------------
// GameUI builds the two DirectX lines of the advanced video settings from format strings
// (OptionsSubVideo.cpp GetNameForDXLevel and the installed-version line): "DirectX v9.0+",
// "DirectX v%.1f" (the hardware level: the shader level GMod picks shaders by) and
// "DirectX v%d.%d" (the installed runtime). With the D3D12 shader API serving the game they
// would describe a device that is not there. Each string is found by its exact bytes in
// GameUI.dll's image, checked to occur once, and rewritten in memory to a text of no greater
// length; the originals are kept so the change can be taken back. Nothing on disk changes.
struct LabelPatch { const char* from; const char* to; char* at; char saved[24]; };
static LabelPatch g_labels[] = {
    { "DirectX v9.0+", "D3D12 (9.0+)", nullptr, {} },      // hardware level 9.2-9.5
    { "DirectX v%.1f", "D3D12 (%.1f)", nullptr, {} },      // other hardware levels
    { "DirectX v%d.%d", "Direct3D 12", nullptr, {} },      // the runtime line (its arguments go unused)
};
static char* FindUnique(HMODULE m, const char* text)
{
    auto base = reinterpret_cast<unsigned char*>(m);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    size_t n = strlen(text) + 1, size = nt->OptionalHeader.SizeOfImage;
    char* found = nullptr;
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++)
    {
        if (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        unsigned char* p = base + sec->VirtualAddress;
        size_t len = (std::min)(size_t(sec->Misc.VirtualSize), size - sec->VirtualAddress);
        for (size_t k = 0; k + n <= len; k++)
            if (p[k] == text[0] && !memcmp(p + k, text, n) && (k == 0 || p[k - 1] == 0))
            {
                if (found) return nullptr;      // twice: not the string we know
                found = reinterpret_cast<char*>(p + k);
            }
    }
    return found;
}
static void PatchVideoLabels()
{
    HMODULE ui = nullptr;
    for (int i = 0; i < 1200 && !(ui = GetModuleHandleW(L"GameUI.dll")); i++) Sleep(100);
    if (!ui) { Log("video labels: GameUI.dll not loaded"); return; }
    int done = 0;
    for (auto& l : g_labels)
    {
        char* at = FindUnique(ui, l.from);
        if (!at) { Log("video labels: \"%s\" not found once in GameUI.dll; left as it is", l.from); continue; }
        size_t n = strlen(l.from) + 1;
        DWORD old;
        if (!VirtualProtect(at, n, PAGE_READWRITE, &old)) continue;
        memcpy(l.saved, at, n);
        memset(at, 0, n);
        memcpy(at, l.to, strlen(l.to));
        VirtualProtect(at, n, old, &old);
        l.at = at;
        done++;
    }
    Log("video labels: %d of 3 show Direct3D 12", done);
    // The Advanced video options get the renderer's anti-aliasing methods and image quality switches (gameui_video.h).
    wchar_t options[MAX_PATH];
    swprintf_s(options, L"%sgthruster-options.txt", g_dir);
    if (const char* why = gameui_video::Install(ui, GetModuleHandleW(L"g64render.dll"), options, Log, SetViewDistance)) Log("video options: stock (%s)", why);
    else Log("video options: the Advanced dialog offers the renderer's settings");
}
// Rewrites the labels once, on a thread of its own (it waits for GameUI.dll). Two renderers can ask: the D3D12 shader
// API inside GMod's material system, or our materialsystem.dll, with which shaderapidx9.dll is never loaded.
static std::atomic<bool> g_videoLabelsStarted{ false };
static void StartVideoLabels()
{
    if (!g_videoLabelsStarted.exchange(true)) CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD { PatchVideoLabels(); return 0; }, nullptr, 0, nullptr));
}
// Our materialsystem.dll always draws with Direct3D 12. It is known to be ours only once it is loaded, which is before
// GameUI.dll: this thread waits for GameUI and then looks.
static void StartVideoLabelsForOurMaterialSystem()
{
    CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD
        {
            for (int i = 0; i < 1200 && !GetModuleHandleW(L"GameUI.dll"); i++) Sleep(100);
            if (GetModuleHandleW(L"materialsystem.dll") && !StockModule(L"materialsystem.dll")) StartVideoLabels();
            return 0;
        }, nullptr, 0, nullptr));
}
// Puts the original strings back. Not run on a module hand-over: the D3D12 renderer stays (the
// module that armed it is pinned), so its labels stay; switching shaderapi_d3d12 off means no patch.
[[maybe_unused]] static void RestoreVideoLabels()
{
    for (auto& l : g_labels)
    {
        if (!l.at) continue;
        size_t n = strlen(l.from) + 1;
        DWORD old;
        if (VirtualProtect(l.at, n, PAGE_READWRITE, &old)) { memcpy(l.at, l.saved, n); VirtualProtect(l.at, n, old, &old); }
        l.at = nullptr;
    }
}

static DWORD WINAPI Main(LPVOID)
{
    HMODULE lua = nullptr;
    while (!(lua = GetModuleHandleW(L"lua_shared.dll")))
    {
        ApplyFsLookupCacheOnce();
        Sleep(500);
    }
    ApplyFsLookupCacheOnce();

    if (!Resolve(lua)) { Log("lua_shared exports missing; giving up"); return 0; }
    Log("attached (pid %lu); lua_shared at %p", GetCurrentProcessId(), lua);
    if (!AnySwitchOn())
    {
        // Nothing of the game is read or changed from here on. What stays is the line a fatal engine error gets in the log,
        // set through tier0's own exported pair of functions, and what DllMain started: the fault lines and the hang watch.
        if (!SafeMode()) Log("no switch is on in gthruster-options.txt: nothing is installed, the module only logs");
        while (!InstallErrorLogOnce()) Sleep(100);
        return 0;
    }
    g_newVm = NewVmOn();
    TelemetryFlags(telemetry::FlagLuaVm, g_newVm);
    if (!g_newVm && NewVmElsewhere(lua))
    {
        // the VM lives in the copy of the module that swapped it, so that copy stays in charge
        Log("an earlier copy of the module runs the new VM in this game; this copy stays out (restart through gthruster64 launch to use it)");
        return 0;
    }
    if (OptionOn("large_block_allocator"))
    {
        const char* why = InstallBigAlloc();
        Log(why ? "large-block allocator not installed: %s" : "large-block allocator installed%s", why ? why : "");
    }

    // A newer build injected into the same game takes over: it signals the quit event,
    // the running instance stops its profiler and releases the mutex.
    wchar_t name[96];
    swprintf_s(name, L"Local\\GThruster64IngameQuit-%lu", GetCurrentProcessId());
    HANDLE quit = CreateEventW(nullptr, TRUE, FALSE, name);
    swprintf_s(name, L"Local\\GThruster64Ingame-%lu", GetCurrentProcessId());
    HANDLE owner = CreateMutexW(nullptr, FALSE, name);
    if (quit) SetEvent(quit);
    DWORD w = owner ? WaitForSingleObject(owner, 5000) : WAIT_FAILED;
    if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) { Log("older instance did not hand over; exiting"); return 0; }
    if (quit) ResetEvent(quit);
    // after the hand-over: an older instance removes its file system hooks before it
    // releases the mutex, so the slots are back to the stock functions here
    if (OptionOn("lookup_cache"))
        if (const char* why = InstallLookupCache()) Log("lookup cache not installed: %s", why);
    if (g_newVm) Log("new VM: game-thread work runs in its lua_pcall");
    else if (!PatchPcall(lua)) { Log("no way to run work on the game thread; exiting"); ReleaseMutex(owner); return 0; }

    // gthruster64 (elevated) sets this while it records; open-only fallback if it made it first
    HANDLE profEvent = CreateEventW(nullptr, TRUE, FALSE, L"Local\\GThruster64Profile");
    if (!profEvent) profEvent = OpenEventW(SYNCHRONIZE, FALSE, L"Local\\GThruster64Profile");
    bool wantProf = false;
    memstat::Schedule memory(GetTickCount64());
    const char* lastWhy = nullptr;
    for (;;)
    {
        if (quit && WaitForSingleObject(quit, 0) == WAIT_OBJECT_0)
        {
            g_relinkOn = false;
            if (g_profiling || g_nSites) { Schedule(TaskProfOff | TaskUnpatch); for (int i = 0; i < 40 && (g_profiling || (g_nSites && !g_unpatched)); i++) Sleep(50); }
            UnpatchPcall();
            if (g_newVm) { NewVmPcallHook(false); NewVmJitAbort(nullptr); NewVmGcTimer(nullptr); }   // the module stays loaded
            RemoveLookupCache();
            RemoveLoading();
            RemovePictures();
            RemoveImageResize();
            RemoveErrorLog();
            Sleep(100);   // let a PcallPre already running on the game thread finish
            Log("handing over to a newer instance");
            ReleaseMutex(owner);
            return 0;
        }
        InstallLoadingOnce();
        InstallImageResizeOnce();
        InstallPicturesOnce();
        InstallErrorLogOnce();
        void* iface = nullptr;
        lua_State* L = ClientState(iface);
        if (!L && g_why != lastWhy) { lastWhy = g_why; Log("%s", g_why); }
        if (L) lastWhy = nullptr;
        if (L != g_L.load())
        {
            if (g_profiling) { g_profiling = false; Log("client state changed while profiling"); }
            g_stateChanges++;
            g_L = L; g_iface = iface;
            if (L) { Log("client state %p (interface %p)", L, iface); Schedule(TaskInit); }
            else Log("no client state");
            wantProf = false;
            memory.MapChanged(GetTickCount64());
        }
        bool luaKnown = false;
        if (const char* why = memory.Due(GetTickCount64(), luaKnown)) LogMemory(why, luaKnown);
        if (L && g_retryAt && GetTickCount64() >= g_retryAt) { g_retryAt = 0; Schedule(TaskInit); }
        static DWORD lastSummary = GetTickCount();
        if (GetTickCount() - lastSummary >= 30000)
        {
            lastSummary = GetTickCount();
            LogGcSummary();
            LogBigAlloc();
            LogLookupCache();
            LogMatCache();
            LogImageResize();
            LogPictures();
            LogSpawnMenu();
            LogSteamProgress();
            LogSqlFiles();
            if (L) Schedule(TaskVprof);   // first time: switch it on; after that: report the last 30 s
            if (L && !g_newVm)  // read only: a byte read from this thread is harmless, a write is not
                Log("lua: %lld lua_pcall calls, %lld task runs, hookmask %02x", g_pcallCalls.load(), g_taskRuns.load(),
                    (*reinterpret_cast<uint8_t**>(reinterpret_cast<char*>(L) + 0x10))[0xC1]);
        }
        bool rec = profEvent && WaitForSingleObject(profEvent, 0) == WAIT_OBJECT_0;
        if (L && rec != wantProf)
        {
            wantProf = rec;
            Schedule(rec ? TaskProfOn : TaskProfOff);
        }
   // spread the relink work: ~10 passes a second
        Sleep(100);
    }
}

// From the loader notification, while lua_shared.dll is being loaded (under the loader lock).
static void ReportNewVm(bool ok, const char* why)
{
    if (ok) Log("lua_vm: %s (%s), before GMod's first Lua state", why, NewVmVersion());
    else Log("lua_vm: stock VM kept: %s", why);
}

// The game is exiting (ExitProcess runs every module's detach on the exiting thread): the
// calls that led here, as module+offset, so an early exit (an engine Error, a failed device)
// names the code that decided it. Read-only; runs once, at process end.
static const char* PathTail(const char* p)
{
    const char* s = strrchr(p, '\\');
    return s ? s + 1 : p;
}
static void LogExitCaller()
{
    void* frames[48];
    USHORT n = CaptureStackBackTrace(0, 48, frames, nullptr);
    char line[2048];
    size_t used = 0;
    int shown = 0;
    for (USHORT i = 0; i < n && shown < 16; i++)
    {
        HMODULE m = nullptr;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(frames[i]), &m) && m)
        {
            GetModuleFileNameA(m, name, MAX_PATH);
            if (m == g_self || !_stricmp(PathTail(name), "ntdll.dll") || !_stricmp(PathTail(name), "kernel32.dll") || !_stricmp(PathTail(name), "kernelbase.dll")) continue;
        }
        int w = snprintf(line + used, sizeof line - used, "%s %s+%llX", shown ? "," : "", PathTail(name),
                         static_cast<unsigned long long>(static_cast<uint8_t*>(frames[i]) - reinterpret_cast<uint8_t*>(m)));
        if (w <= 0 || size_t(w) >= sizeof line - used) break;
        used += size_t(w);
        shown++;
    }
    Log("process exit, called from:%s", shown ? line : " (no game frames)");
}

// ---- Hang report ------------------------------------------------------------------------
// When the game's window stops answering messages, or no frame ends (once frames have begun, and not while a map loads),
// for 15 s, every thread's call stack goes to the log as module+offset,
// twice (15 s and 45 s into the hang): a stack that moved between the two is busy, one that did not is waiting. Each thread
// is suspended only while its registers and the top of its stack are copied; the copy is unwound once the thread runs again.
// The unwinder's function lookup takes the loader's function table locks, and a stopped thread may hold them (it may be
// inside LoadLibrary), so nothing is looked up, allocated or logged while a thread is stopped.
struct HangStack
{
    DWORD thread = 0;
    int count = 0;
    DWORD64 rip[24] = {};
};

#include "stackcopy.h"

static void LogAllThreadStacks(const char* when)
{
    std::vector<DWORD> ids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te{ sizeof te };
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
        if (te.th32OwnerProcessID == GetCurrentProcessId() && te.th32ThreadID != GetCurrentThreadId()) ids.push_back(te.th32ThreadID);
    CloseHandle(snap);
    std::vector<HangStack> stacks(ids.size());
    const auto copy = std::make_unique<StackCopy>();
    for (size_t i = 0; i < ids.size(); i++)
    {
        stacks[i].thread = ids[i];
        HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, ids[i]);
        if (!t) continue;
        stacks[i].count = SampleThreadStack(t, *copy, stacks[i].rip, int(std::size(stacks[i].rip)));
        CloseHandle(t);
    }
    Log("hang: %s; %zu threads:", when, stacks.size());
    for (const HangStack& s : stacks)
    {
        char line[2048];
        size_t used = 0;
        for (int f = 0; f < s.count; f++)
        {
            HMODULE m = nullptr;
            char name[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(s.rip[f]), &m) && m)
                GetModuleFileNameA(m, name, MAX_PATH);
            const int w = m ? snprintf(line + used, sizeof line - used, " %s+%llX", PathTail(name), static_cast<unsigned long long>(s.rip[f] - reinterpret_cast<DWORD64>(m)))
                            : snprintf(line + used, sizeof line - used, " %llX", static_cast<unsigned long long>(s.rip[f]));
            if (w <= 0 || size_t(w) >= sizeof line - used) break;
            used += size_t(w);
        }
        line[used] = 0;
        char label[128] = "";
        if (HANDLE t = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, s.thread))
        {
            PWSTR description = nullptr;
            if (SUCCEEDED(GetThreadDescription(t, &description)) && description)
            {
                if (*description) snprintf(label, sizeof label, " \"%ls\"", description);
                LocalFree(description);
            }
            CloseHandle(t);
        }
        Log("hang: thread %lu%s:%s", s.thread, label, s.count ? line : " (no stack)");
    }
}

// The place of an address as module+offset, or the bare address outside every module.
static void DescribeAddress(DWORD64 address, char* out, size_t size)
{
    HMODULE m = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(address), &m) && m)
    {
        GetModuleFileNameA(m, name, MAX_PATH);
        snprintf(out, size, "%s+%llX", PathTail(name), static_cast<unsigned long long>(address - reinterpret_cast<DWORD64>(m)));
    }
    else snprintf(out, size, "%llX", static_cast<unsigned long long>(address));
}

// ---- Slow frame report ----------------------------------------------------------------------
// A frame of the game thread that lasts over 200 ms is sampled every few milliseconds from then on; when it ends after
// 500 ms or more, the log gets the places that were on the game thread's stack in the most samples (counted once per
// sample, so a caller counts every sample spent below it) and the most frequent whole stacks. The first 12 slow frames; a frame
// a map load runs in is not one of them.
static void LogSlowFrame(uint64_t frame, ULONGLONG ms, const std::vector<HangStack>& samples)
{
    std::unordered_map<DWORD64, int> inclusive;
    std::unordered_map<std::string, int> whole;
    for (const HangStack& s : samples)
    {
        std::vector<DWORD64> seen;
        std::string key(reinterpret_cast<const char*>(s.rip), size_t((std::min)(s.count, 14)) * sizeof(DWORD64));
        whole[key]++;
        for (int f = 0; f < s.count; f++)
        {
            if (std::find(seen.begin(), seen.end(), s.rip[f]) != seen.end()) continue;
            seen.push_back(s.rip[f]);
            inclusive[s.rip[f]]++;
        }
    }
    Log("slow frame %llu: %llu ms, %zu samples of the game thread; places by samples:", static_cast<unsigned long long>(frame),
        static_cast<unsigned long long>(ms), samples.size());
    std::vector<std::pair<int, DWORD64>> places;
    for (const auto& [address, count] : inclusive) places.push_back({ count, address });
    std::sort(places.begin(), places.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = 0; i < places.size() && i < 40; i++)
    {
        char where[MAX_PATH + 32];
        DescribeAddress(places[i].second, where, sizeof where);
        Log("slow frame %llu:   %5.1f%% %s", static_cast<unsigned long long>(frame), 100.0 * places[i].first / samples.size(), where);
    }
    std::vector<std::pair<int, const std::string*>> stacks;
    for (const auto& [key, count] : whole) stacks.push_back({ count, &key });
    std::sort(stacks.begin(), stacks.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = 0; i < stacks.size() && i < 4; i++)
    {
        char line[2048];
        size_t used = 0;
        const auto* rips = reinterpret_cast<const DWORD64*>(stacks[i].second->data());
        for (size_t f = 0; f < stacks[i].second->size() / sizeof(DWORD64); f++)
        {
            char where[MAX_PATH + 32];
            DescribeAddress(rips[f], where, sizeof where);
            const int w = snprintf(line + used, sizeof line - used, " %s", where);
            if (w <= 0 || size_t(w) >= sizeof line - used) break;
            used += size_t(w);
        }
        line[used] = 0;
        Log("slow frame %llu: stack in %d samples:%s", static_cast<unsigned long long>(frame), stacks[i].first, line);
    }
}

// What the watcher threads below know of the game's frames: how many have ended and which thread runs them. The engine
// frame counts them when engine_frame is installed; otherwise the profiler does, whose MarkFrame the engine calls at the end
// of every frame, and the game thread is the one that switched it on. 0 frames: neither is on, and nothing is watched.
static uint64_t WatchedFrames()
{
    if (const uint64_t frames = engineframe::ReadStats().frames) return frames;
    const VpInt count = g_watchCount.load(std::memory_order_acquire);
    return count ? uint64_t(count(g_watchProf)) : 0;
}
static DWORD WatchedGameThread()
{
    const DWORD id = engineframe::FrameThreadId();
    return id ? id : g_gameTid;
}
// A map load is one frame of many seconds, or a few of them: neither a slow frame nor a hang. Known while the loading screen
// follows the loads (loadscreen.h); both are plain reads of what the game thread and the engine write.
static bool MapLoadRuns() { return loadscreen::g_load.active || loadscreen::Loading(); }

static DWORD WINAPI SlowFrameWatch(LPVOID)
{
    // A frame is looked at every 50 ms until it has run 200 ms; from then on its stack is sampled every 4 ms.
    constexpr DWORD WatchMs = 50, SampleMs = 4;
    constexpr ULONGLONG SlowAfterMs = 200, ReportFromMs = 500;
    uint64_t lastFrames = 0;
    ULONGLONG frameStart = GetTickCount64();
    std::vector<HangStack> samples;
    const auto copy = std::make_unique<StackCopy>();
    int logged = 0;
    HANDLE thread = nullptr;
    DWORD threadId = 0;
    bool sampling = false;
    bool loadSeen = false;   // a map load ran in the frame watched: it is long by the load, and left alone to its end
    while (logged < 12)
    {
        Sleep(sampling ? SampleMs : WatchMs);
        const uint64_t frames = WatchedFrames();
        const ULONGLONG now = GetTickCount64();
        if (frames != lastFrames)
        {
            if (lastFrames != 0 && now - frameStart >= ReportFromMs && !samples.empty()) { LogSlowFrame(lastFrames, now - frameStart, samples); logged++; }
            samples.clear();
            lastFrames = frames;
            frameStart = now;
            sampling = false;
            loadSeen = false;
            continue;
        }
        if (!loadSeen && MapLoadRuns()) { loadSeen = true; samples.clear(); }
        sampling = frames != 0 && !loadSeen && now - frameStart >= SlowAfterMs;
        if (!sampling) continue;
        const DWORD id = WatchedGameThread();
        if (!id) continue;
        if (id != threadId)
        {
            if (thread) CloseHandle(thread);
            thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, id);
            threadId = thread ? id : 0;
            if (!thread) continue;
        }
        if (samples.size() >= 4000) continue;
        HangStack sample;
        sample.thread = id;
        sample.count = SampleThreadStack(thread, *copy, sample.rip, int(std::size(sample.rip)));
        if (sample.count) samples.push_back(sample);
    }
    if (thread) CloseHandle(thread);
    return 0;
}

// ---- Long frame stacks (option long_frame_stacks, engine/longframe.h) -----------------------
// A frame that runs past 12 ms is sampled about every 2 ms from then on: the game thread, the render thread and the draw
// workers. When it ends, the log gets each one's most frequent stacks. A thread stands still only while its stack is copied,
// and nothing is looked up in a file meanwhile: a sampler that loads symbols with the thread suspended makes long frames itself.
constexpr double LongFrameMs = 12, LongFrameSampledMs = 200;   // from there on the slow frame watch samples

struct WatchedThread
{
    std::string name;
    HANDLE handle;
    DWORD id;
    longframe::ThreadStacks stacks;
};

static void CloseThreads(std::vector<WatchedThread>& threads)
{
    for (const WatchedThread& t : threads) CloseHandle(t.handle);
    threads.clear();
}

// The game thread, the render thread, and every thread named as a draw worker (matsys/parallel_draws.cpp).
static std::vector<WatchedThread> FindFrameThreads(DWORD game, DWORD render)
{
    std::vector<WatchedThread> threads;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return threads;
    THREADENTRY32 te{ sizeof te };
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
    {
        if (te.th32OwnerProcessID != GetCurrentProcessId()) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        const char* name = te.th32ThreadID == game ? "game thread" : te.th32ThreadID == render ? "render thread" : nullptr;
        PWSTR description = nullptr;
        if (!name && SUCCEEDED(GetThreadDescription(h, &description)) && description)
        {
            if (!wcscmp(description, L"g64 draw worker")) name = "draw worker";
            LocalFree(description);
        }
        if (name) threads.push_back({ name, h, te.th32ThreadID, {} });
        else CloseHandle(h);
    }
    CloseHandle(snap);
    return threads;
}

static void LogLongFrame(uint64_t frame, double ms, const std::vector<WatchedThread>& threads)
{
    Log("long frame %llu: %.1f ms, stacks from %.0f ms on:", static_cast<unsigned long long>(frame), ms, LongFrameMs);
    for (const WatchedThread& t : threads)
        for (const longframe::ThreadStacks::Seen& seen : t.stacks.Top(3))
        {
            char line[2048] = "";
            size_t used = 0;
            for (int f = 0; f < seen.stack.count && f < longframe::KeyDepth; f++)
            {
                char where[MAX_PATH + 32];
                DescribeAddress(seen.stack.rip[f], where, sizeof where);
                const int w = snprintf(line + used, sizeof line - used, " %s", where);
                if (w <= 0 || size_t(w) >= sizeof line - used) break;
                used += size_t(w);
            }
            Log("long frame %llu:   %s, %d of %d samples:%s", static_cast<unsigned long long>(frame), t.name.c_str(), seen.samples, t.stacks.Samples(), line);
        }
}

static DWORD WINAPI LongFrameWatch(LPVOID)
{
    constexpr int MaxReports = 200;
    constexpr LONGLONG PeriodTicks = 2 * 10000;            // 2 ms in the timer's 100 ns units
    constexpr ULONGLONG RefreshThreadsMs = 10000;          // draw workers start after the map is up
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) { Log("long frames: not watched (no high-resolution timer)"); return 0; }
    LARGE_INTEGER frequency, now, frameStart;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&frameStart);
    uint64_t lastFrames = 0;
    std::vector<WatchedThread> threads;
    ULONGLONG threadsAt = 0;
    const auto copy = std::make_unique<StackCopy>();
    for (int reports = 0; reports < MaxReports;)
    {
        LARGE_INTEGER due;
        due.QuadPart = -PeriodTicks;
        if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) break;
        WaitForSingleObject(timer, INFINITE);
        const uint64_t frames = WatchedFrames();
        QueryPerformanceCounter(&now);
        const double ms = double(now.QuadPart - frameStart.QuadPart) * 1000.0 / double(frequency.QuadPart);
        if (frames != lastFrames)
        {
            const bool sampled = std::any_of(threads.begin(), threads.end(), [](const WatchedThread& t) { return t.stacks.Samples() > 0; });
            if (sampled)
            {
                if (lastFrames) { LogLongFrame(lastFrames, ms, threads); reports++; }
                for (WatchedThread& t : threads) t.stacks.Clear();
            }
            lastFrames = frames;
            frameStart = now;
            if (GetTickCount64() - threadsAt >= RefreshThreadsMs)
            {
                CloseThreads(threads);
                threads = FindFrameThreads(WatchedGameThread(), QueueRenderThread());
                threadsAt = GetTickCount64();
            }
            continue;
        }
        if (!frames || ms < LongFrameMs || ms > LongFrameSampledMs) continue;
        for (WatchedThread& t : threads)
        {
            longframe::Stack stack;
            stack.count = SampleThreadStack(t.handle, *copy, reinterpret_cast<DWORD64*>(stack.rip), longframe::MaxDepth);
            t.stacks.Add(stack);
        }
    }
    CloseThreads(threads);
    CloseHandle(timer);
    return 0;
}

#include "session/module.h"

static HWND GameWindow()
{
    struct Find { DWORD pid; HWND found; } find{ GetCurrentProcessId(), nullptr };
    EnumWindows([](HWND w, LPARAM p) -> BOOL {
        auto* f = reinterpret_cast<Find*>(p);
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        char cls[32];
        if (pid != f->pid || !GetClassNameA(w, cls, sizeof cls) || strcmp(cls, "Valve001") != 0) return TRUE;
        f->found = w;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&find));
    return find.found;
}

static DWORD WINAPI HangWatch(LPVOID)
{
    ULONGLONG hungSince = 0;
    uint64_t lastFrames = 0;
    int reports = 0;
    for (;;)
    {
        Sleep(1000);
        // The frame count is read the way the 30 s summary reads it: a plain load, torn-free on x64.
        const uint64_t frames = WatchedFrames();
        const bool framesStopped = frames != 0 && frames == lastFrames && !MapLoadRuns();
        lastFrames = frames;
        HWND w = GameWindow();
        const bool windowHung = w && IsHungAppWindow(w);
        if (!framesStopped && !windowHung) { hungSince = 0; reports = 0; continue; }
        const ULONGLONG now = GetTickCount64();
        if (!hungSince) hungSince = now;
        const ULONGLONG hung = now - hungSince;
        if ((reports == 0 && hung >= 15000) || (reports == 1 && hung >= 45000))
        {
            char when[160];
            snprintf(when, sizeof when, "%s s with %s%s%s, at frame %llu", reports == 0 ? "15" : "45", framesStopped ? "no frame ended" : "",
                     framesStopped && windowHung ? " and " : "", windowHung ? "the window not answering" : "", static_cast<unsigned long long>(frames));
            LogAllThreadStacks(when);
            reports++;
        }
    }
}

// First-chance hardware faults (access violation, stack overrun, illegal instruction, divide by zero), the first 16 of the
// process, as module+offset with the log flushed: a fault the game's own handler turns into a silent exit still names its
// place. Language exceptions (C++, LuaJIT's error unwinding) are not faults and are not looked at.
static LONG CALLBACK LogFault(EXCEPTION_POINTERS* info)
{
    static std::atomic<int> logged{ 0 };
    const DWORD code = info->ExceptionRecord->ExceptionCode;
    const bool fault = code == EXCEPTION_ACCESS_VIOLATION || code == 0xC0000409 /* stack buffer overrun */ || code == EXCEPTION_ILLEGAL_INSTRUCTION ||
                       code == EXCEPTION_INT_DIVIDE_BY_ZERO || code == EXCEPTION_STACK_OVERFLOW || code == 0xC0000374 /* heap corruption */;
    if (!fault || InUnwind() || profiler::detail::t_guardedRead || logged.fetch_add(1) >= 16) return EXCEPTION_CONTINUE_SEARCH;
    sessionmodule::HurryUp();
    void* at = info->ExceptionRecord->ExceptionAddress;
    HMODULE m = nullptr;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(at), &m) && m)
        GetModuleFileNameA(m, name, MAX_PATH);
    const ULONG_PTR* p = info->ExceptionRecord->ExceptionInformation;
    Log("fault 0x%08lX at %s+%llX (access %llu at %llX), thread %lu", code, PathTail(name),
        static_cast<unsigned long long>(static_cast<uint8_t*>(at) - reinterpret_cast<uint8_t*>(m)),
        static_cast<unsigned long long>(info->ExceptionRecord->NumberParameters > 0 ? p[0] : 0),
        static_cast<unsigned long long>(info->ExceptionRecord->NumberParameters > 1 ? p[1] : 0), GetCurrentThreadId());
    // the callers, unwound from the fault's context with the x64 unwind tables; a stack pointer that leads nowhere readable
    // gives none
    constexpr int Callers = 32;
    CONTEXT ctx = *info->ContextRecord;
    DWORD64 rips[Callers + 1];   // the fault's own address first
    DWORD64 low = 0, high = 0;
    const int frames = ReadableRange(ctx.Rsp, low, high) ? UnwindWithin(ctx, low, high, rips, int(std::size(rips))) : 0;
    char line[1900];
    size_t used = 0;
    for (int frame = 1; frame < frames; frame++)
    {
        HMODULE caller = nullptr;
        char callerName[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(rips[frame]), &caller) && caller)
            GetModuleFileNameA(caller, callerName, MAX_PATH);
        const int w = snprintf(line + used, sizeof line - used, " %s+%llX", PathTail(callerName),
                               static_cast<unsigned long long>(rips[frame] - reinterpret_cast<DWORD64>(caller)));
        if (w <= 0 || size_t(w) >= sizeof line - used) break;
        used += size_t(w);
    }
    if (used) Log("fault callers:%s", line);
    if (const G64Core* c = g_core.load()) c->LogFlush();
    return EXCEPTION_CONTINUE_SEARCH;
}

extern "C" void Sa12SetProfiler(void (*add)(int id, uint64_t ticks), int (*idOf)(const char* name), void (*nameThread)(const char* name));

// The profiler of the renderer (g64render.dll) is the core's, once both are there.
static void ConnectRenderProfiler(const G64Core* c)
{
    if (GetModuleHandleW(L"g64render.dll")) Sa12SetProfiler(c->ProfAdd, c->ProfId, c->ProfNameThread);
}

// Loads the core from this module's folder and switches the log and the renderer's profiler over to it.
static void ConnectCore()
{
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%sgthruster64_core.dll", g_dir);
    HMODULE m = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    auto get = m ? reinterpret_cast<G64CoreGetFn>(GetProcAddress(m, "G64CoreGet")) : nullptr;
    const G64Core* c = get ? get() : nullptr;
    if (!c || c->size < sizeof(G64Core))
    {
        Log("core: gthruster64_core.dll %s; the log writes each line itself", m ? "is too old" : "not found");
        return;
    }
    wchar_t log[MAX_PATH];
    swprintf_s(log, L"%sgthruster64-dll.log", g_dir);
    if (!c->LogOpen(log))
    {
        Log("core: the core could not open the log (error %lu); the log writes each line itself", GetLastError());
        return;
    }
    g_core.store(c, std::memory_order_release);
    ConnectRenderProfiler(c);
    Log("core: log on its own thread, %d job workers, %d threads a frame loop, slow-frame report from %.0f ms", c->Workers(), c->TeamThreads(), SlowFrameMs);
}

// The first request for the shader API (sa12_hook.h): loads g64render.dll and hands it the log, the profiler and the switches.
// Not in DllMain, which would load a DLL under the loader lock.
static const char* PrepareRenderer()
{
    if (!g64render::LoadRenderDll()) return "g64render.dll was not found beside the module";
    sa12::Sa12SetLog([](const char* line) { Log("%s", line); }, [](const char* name, int* rc) -> void* { return sa12::g_stock ? sa12::g_stock(name, rc) : nullptr; });
    if (const G64Core* c = g_core.load(std::memory_order_acquire)) ConnectRenderProfiler(c);
    Sa12SetSwitches(OptionOn("shaderapi_constant_reuse"), OptionOn("shaderapi_depth_only_draws"), OptionOn("shaderapi_texture_heaps"));
    Sa12SetWarmup(OptionOn("shaderapi_warmup"), nullptr);
    Sa12SetImageQuality(OptionOn("gfx_aa"), OptionOn("gfx_mip_bias"), OptionOn("gfx_shadow_res"),
                        OptionOn("gfx_ssao"), OptionOn("gfx_soft_shadows"), OptionOn("gfx_hdr_tonemap"), OptionOn("gfx_reversed_z"));
    if (!SafeMode())
    {
        const std::wstring options = std::wstring(g_dir) + L"gthruster-options.txt";
        Sa12SetRenderScale(atoi(gtl::ReadOptionValue(options, "gfx_render_scale").c_str()));     // no value: 0, off
    }
    Sa12SetHdr(OptionOn("gfx_hdr_output"));
    Sa12SetGpuFlex(OptionOn("gfx_gpu_flex") || (OptionOn("mod_studiorender") && OptionOn("mod_materialsystem")));   // our studiorender flexes on the GPU only
    Sa12SetShaderEvents([](uint32_t kind, float ms, int st, int dyn, const char* file) { GtTelemetryEvent(kind, ms, st, dyn, file); });
    return nullptr;
}

// Started from DllMain holding a reference to this module, which it drops as it ends, so an unload
// cannot take the code away while it runs.
static DWORD WINAPI ConnectCoreThread(void* self)
{
    ConnectCore();
    FreeLibraryAndExitThread(static_cast<HMODULE>(self), 0);
}

BOOL APIENTRY DllMain(HMODULE h, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_DETACH && reserved)
    {
        // process exit: every other thread is gone; write what the core still holds, then log directly
        if (const G64Core* c = g_core.exchange(nullptr)) c->LogExitDrain();
        sessionmodule::FinishAtExit();
        g_generatedFramesLog.EndStay();
        LogExitCaller();
        return TRUE;
    }
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_self = h;
        DisableThreadLibraryCalls(h);
        GetModuleFileNameW(h, g_dir, MAX_PATH);
        if (auto slash = wcsrchr(g_dir, L'\\')) slash[1] = 0;
        logrotate::RotateOnce(std::wstring(g_dir) + L"gthruster64-dll.log");
        HMODULE ref;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&ConnectCoreThread), &ref))
            if (HANDLE t = CreateThread(nullptr, 0, ConnectCoreThread, ref, 0, nullptr)) CloseHandle(t);
        TraceLoggingRegister(g_tl);
        AddVectoredExceptionHandler(1, LogFault);
        LogBuild();
        if (SafeMode()) Log("safe mode: the launcher found game binaries that were not tested with this build; nothing is installed, the module only logs");
        redirect::Arm(g_dir, OptionOn, Log);
        TelemetryOpen();
        profiler::Open();            // waits until the companion asks for a profile
        if (OptionOn("lua_vm"))
        {
            char why[200];
            if (NewVmArm(ReportNewVm, why, sizeof why)) Log("lua_vm: %s", why);
            else Log("lua_vm: not possible in this game: %s (start it with: gthruster64 launch)", why);
            if (!OptionOn("gc_udata_move")) { NewVmUdMove(false); Log("lua_vm: every userdata on the finalizer walk (gc_udata_move=0)"); }
            NewVmJitCov(OptionOn("jit_coverage"), OptionOn("jit_many_targets"));
            if (!OptionOn("jit_coverage")) Log("lua_vm: JIT coverage changes off (jit_coverage=0)");
            else if (!OptionOn("jit_many_targets")) Log("lua_vm: call sites with many targets compiled as chains (jit_many_targets=0)");
            if (!OptionOn("lua_pairs_order")) { NewVmPairsOrder(false); Log("lua_vm: pairs() order changes with every start (lua_pairs_order=0)"); }
            NewVmTypeChecks(OptionOn("jit_type_checks"));
            if (!OptionOn("jit_type_checks")) Log("lua_vm: compiled Lua calls the game's type checks (jit_type_checks=0)");
            NewVmEntityCalls(OptionOn("jit_entity_calls"));
            if (!OptionOn("jit_entity_calls")) Log("lua_vm: compiled Lua calls the game's entity and vector functions (jit_entity_calls=0)");
        }
        if (OptionOn("mod_materialsystem")) StartVideoLabelsForOurMaterialSystem();
        else if (OptionOn("gfx_frame_generation")) Log("frame generation: not used (gfx_frame_generation needs mod_materialsystem=1)");
        if (OptionOn("shaderapi_d3d12"))
        {
            // the material system gets the native D3D12 shader API (sa12/, in g64render.dll); shaderapidx9 if no D3D12 device can be made
            sa12::g_prepare = &PrepareRenderer;
            char why[200];
            HMODULE pinned;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&DllMain), &pinned))
                Log("shaderapi_d3d12: not armed (could not pin the module)");
            else if (sa12::Arm([](bool ok, const char* w)
                {
                    // Called first from the loader notification of shaderapidx9.dll (the export is patched, g64render.dll is not
                    // loaded yet and must not be: that is the loader lock), then from the first interface request, after
                    // PrepareRenderer loaded it. Only the second turns the renderer's telemetry on.
                    const bool serving = ok && GetModuleHandleW(L"g64render.dll") != nullptr;
                    g_sa12On = serving;
                    if (serving && g_tm) g_tm->header.renderer = telemetry::RendererD3D12;
                    if (serving) profiler::SetRenderThreadSource(Sa12PresentThread);
                    Log("shaderapi_d3d12: %s%s", ok ? "" : "failed: ", w);
                    if (ok) StartVideoLabels();
                }, [](const char* line) { Log("%s", line); }, why, sizeof why))
                Log("shaderapi_d3d12: %s", why);
            else Log("shaderapi_d3d12: not possible in this game: %s (start it with: gthruster64 launch)", why);
        }
        CloseHandle(CreateThread(nullptr, 0, Main, nullptr, 0, nullptr));
        HMODULE pinnedSelf;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&HangWatch), &pinnedSelf))
        {
            CloseHandle(CreateThread(nullptr, 0, HangWatch, nullptr, 0, nullptr));
            // the two frame watchers need somebody who counts frames (WatchedFrames)
            const bool framesCounted = OptionOn("engine_frame") || ProfilerWanted();
            if (framesCounted) CloseHandle(CreateThread(nullptr, 0, SlowFrameWatch, nullptr, 0, nullptr));
            if (OptionOn("long_frame_stacks") && !sessionmodule::Wanted())
            {
                if (framesCounted) CloseHandle(CreateThread(nullptr, 0, LongFrameWatch, nullptr, 0, nullptr));
                else Log("long frames: not watched (long_frame_stacks needs engine_frame=1 or the engine's profiler: fast_profiler=1)");
            }
        }
    }
    return TRUE;
}
