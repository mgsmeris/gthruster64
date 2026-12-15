// Step 5 of docs/luajit-swap.md: the module's Lua-side features, rebuilt inside the new VM.
// Included by vmdiff.cpp (after the stock lua_shared is loaded, before its exports are
// redirected).
//   1. Userdata off the finalizer walk: the same userdata and finalizer scenario runs in
//      both VMs and must give the same finalizer counts; the new VM must have moved the
//      finalizer-free userdata and put back those that gained a __gc.
//   2. GC phase timers: the walk with the move on must be much shorter than with it off.
//   3. JIT monitor: aborts arrive with chunk, line and reason; flushes are counted.
#pragma once
#include "obj/luajit/src/lj_gmodapi.h"

namespace gcport
{
struct Fns
{
    lua_State* (*newstate)();
    void (*close)(lua_State*);
    void* (*newuserdata)(lua_State*, size_t);
    int (*setmetatable)(lua_State*, int);
    void (*createtable)(lua_State*, int, int);
    void (*setfield)(lua_State*, int, const char*);
    void (*rawseti)(lua_State*, int, int);
    void (*rawgeti)(lua_State*, int, int);
    void (*pushcclosure)(lua_State*, lua_CFunction, int);
    int (*gc)(lua_State*, int, int);
    void (*settop)(lua_State*, int);
    void (*pushvalue)(lua_State*, int);
};

static Fns Linked()
{
    return { luaL_newstate, lua_close, lua_newuserdata, lua_setmetatable, lua_createtable, lua_setfield,
             lua_rawseti, lua_rawgeti, lua_pushcclosure, lua_gc, lua_settop, lua_pushvalue };
}

static bool Stock(HMODULE m, Fns& f)
{
    bool ok = true;
    auto get = [&](auto& p, const char* n) { p = reinterpret_cast<std::remove_reference_t<decltype(p)>>(GetProcAddress(m, n)); ok &= p != nullptr; };
    get(f.newstate, "luaL_newstate"); get(f.close, "lua_close"); get(f.newuserdata, "lua_newuserdata");
    get(f.setmetatable, "lua_setmetatable"); get(f.createtable, "lua_createtable"); get(f.setfield, "lua_setfield");
    get(f.rawseti, "lua_rawseti"); get(f.rawgeti, "lua_rawgeti"); get(f.pushcclosure, "lua_pushcclosure");
    get(f.gc, "lua_gc"); get(f.settop, "lua_settop"); get(f.pushvalue, "lua_pushvalue");
    return ok;
}

static int g_fin;
static int Fin(lua_State*) { g_fin++; return 0; }

// Stack: 1 = metatable A (no __gc yet), 2 = metatable B (__gc), 3 = table of kept userdata.
// n userdata: every 50th (i % 50 == 7) gets B and is dropped, the rest get A and one in ten
// is kept. Then 100 more get A, are kept, and later switch to B. Collect: only B's dead
// ones are finalized. Then A gains a __gc and everything is dropped: every kept one is
// finalized. "fin1 fin2" must be the same in both VMs (2000 and 10100 for n = 100000).
static std::string Scenario(const Fns& f, int n, void (*inspect)(lua_State*) = nullptr)
{
    lua_State* L = f.newstate();
    f.createtable(L, 0, 0);
    f.createtable(L, 0, 1); f.pushcclosure(L, Fin, 0); f.setfield(L, 2, "__gc");
    f.createtable(L, 0, 0);
    g_fin = 0;
    int keep = 0;
    for (int i = 0; i < n; i++)
    {
        f.newuserdata(L, 16);
        f.pushvalue(L, i % 50 == 7 ? 2 : 1);
        f.setmetatable(L, -2);
        if (i % 10 == 0) f.rawseti(L, 3, ++keep); else f.settop(L, 3);
    }
    for (int i = 0; i < 100; i++) { f.newuserdata(L, 16); f.pushvalue(L, 1); f.setmetatable(L, -2); f.rawseti(L, 3, ++keep); }
    for (int j = keep - 99; j <= keep; j++) { f.rawgeti(L, 3, j); f.pushvalue(L, 2); f.setmetatable(L, -2); f.settop(L, 3); }
    f.gc(L, LUA_GCCOLLECT, 0); f.gc(L, LUA_GCCOLLECT, 0);
    int fin1 = g_fin;
    f.pushcclosure(L, Fin, 0); f.setfield(L, 1, "__gc");
    f.settop(L, 2); f.createtable(L, 0, 0);
    f.gc(L, LUA_GCCOLLECT, 0); f.gc(L, LUA_GCCOLLECT, 0);
    int fin2 = g_fin - fin1;
    if (inspect) inspect(L);
    f.close(L);
    return std::to_string(fin1) + " " + std::to_string(fin2);
}

static GmodGcState g_seen;
static void Inspect(lua_State* L) { gmod_gcstate(L, &g_seen, 0); }

static uint64_t g_phase[GMOD_GCT__MAX], g_calls[GMOD_GCT__MAX];
static void Timer(lua_State*, int phase, uint64_t ticks) { if (phase >= 0 && phase < GMOD_GCT__MAX) { g_phase[phase] += ticks; g_calls[phase]++; } }

// A garbage-heavy workload run on incremental steps only (no full collection): tables,
// strings and userdata with a __gc that counts. Returns what Lua computed.
static std::string StepWorkload(bool timed)
{
    memset(g_phase, 0, sizeof g_phase); memset(g_calls, 0, sizeof g_calls);
    lua_State* L = luaL_newstate();
    luaL_openlibs(L);
    if (timed) gmod_set_gctimer(Timer);
    const char* chunk =
        "local fin = 0\n"
        "local mt = { __gc = function() fin = fin + 1 end }\n"
        "local keep, sum = {}, 0\n"
        "for i = 1, 400000 do\n"
        "  local t = { i, i * 2, s = 'k' .. (i % 5000) }\n"
        "  sum = sum + t[2] + #t.s\n"
        "  if i % 50 == 0 then local u = newproxy(true); getmetatable(u).__gc = mt.__gc end\n"
        "  if i % 1000 == 0 then keep[#keep + 1] = t end\n"
        "end\n"
        "return sum .. ' ' .. #keep .. ' ' .. fin";
    std::string out = luaL_dostring(L, chunk) == 0 ? lua_tostring(L, -1) : std::string("error: ") + lua_tostring(L, -1);
    gmod_set_gctimer(nullptr);
    lua_close(L);
    return out;
}

// Ticks of the finalizer walk in one full collection with n live userdata.
static uint64_t WalkTicks(int n, bool move)
{
    gmod_set_udmove(move);
    lua_State* L = luaL_newstate();
    lua_createtable(L, 0, 0);
    lua_createtable(L, n, 0);
    for (int i = 1; i <= n; i++) { lua_newuserdata(L, 16); lua_pushvalue(L, 1); lua_setmetatable(L, -2); lua_rawseti(L, 2, i); }
    lua_gc(L, LUA_GCCOLLECT, 0);
    memset(g_phase, 0, sizeof g_phase);
    gmod_set_gctimer(Timer);
    lua_gc(L, LUA_GCCOLLECT, 0);
    gmod_set_gctimer(nullptr);
    lua_close(L);
    gmod_set_udmove(1);
    return g_phase[GMOD_GCT_SEPARATE];
}

struct Abort { const void* pc; int line, op, reason, val; char chunk[32]; };
static Abort g_aborts[256];
static int g_nAborts, g_blacklisted;
static void OnAbort(const GmodJitAbort* a)
{
    if (!a->val) g_blacklisted++;
    if (g_nAborts == 256) return;
    Abort& e = g_aborts[g_nAborts++];
    e = { a->pc, a->line, a->op, a->reason, a->val, {} };
    strncpy_s(e.chunk, a->chunk, _TRUNCATE);
}

static int Test(HMODULE stock)
{
    int bad = 0;
    auto expect = [&](bool ok, const std::string& what) { printf("  %s: %s\n", ok ? "ok" : "FAIL", what.c_str()); if (!ok) bad++; };
    printf("step 5 (module features inside the new VM):\n");

    // 1. userdata off the finalizer walk
    Fns s{};
    if (!Stock(stock, s)) { printf("  FAIL: stock exports missing\n"); return 1; }
    std::string a = Scenario(s, 100000), b = Scenario(Linked(), 100000, Inspect);
    expect(a == b && a == "2000 10100", "finalizers (dead __gc, then kept ones after __gc was added): stock " + a + ", new " + b);
    expect(g_seen.udmoved == 98093, "userdata kept off the walk: " + std::to_string(g_seen.udmoved) + " (98100 without a __gc, less the metatable's first 7)");
    expect(g_seen.udback == 9999, "put on the walk when their metatable gained a __gc: " + std::to_string(g_seen.udback) + " (9999 of the 10000 kept; one was on it)");
    uint64_t heapOn = g_seen.total;
    gmod_set_udmove(0);
    std::string c = Scenario(Linked(), 100000, Inspect);
    gmod_set_udmove(1);
    expect(c == a && g_seen.udmoved == 0, "switched off: same finalizers (" + c + "), nothing moved");
    expect(heapOn <= g_seen.total + 1024, "everything freed with the move as without: heap " + std::to_string(heapOn) + " vs " + std::to_string(g_seen.total) + " bytes");

    // 2. GC phase timers: the walk with 300000 live Vector-like userdata
    uint64_t off = WalkTicks(300000, false), on = WalkTicks(300000, true);
    char line[160];
    snprintf(line, sizeof line, "finalizer walk over 300000 userdata: %.2f M ticks without the move, %.3f M with it", off / 1e6, on / 1e6);
    expect(off > 0 && on * 4 < off, line);
    {
        lua_State* L = luaL_newstate();
        luaL_openlibs(L);
        luaL_dostring(L, "W = {} for i = 1, 3 do W[i] = setmetatable({}, {__mode = 'k'}) end");
        memset(g_phase, 0, sizeof g_phase); memset(g_calls, 0, sizeof g_calls);
        gmod_set_gctimer(Timer);
        lua_gc(L, LUA_GCCOLLECT, 0);
        gmod_set_gctimer(nullptr);
        GmodGcState st; gmod_gcstate(L, &st, 1);
        bool all = true;
        for (int p = 0; p < GMOD_GCT_STRRESIZE; p++) all &= g_phase[p] > 0;
        expect(all && g_phase[GMOD_GCT_ATOMIC] >= g_phase[GMOD_GCT_SEPARATE], "every atomic sub-phase timed, inside the atomic total");
        expect(st.weak >= 3, "weak tables seen after atomic: " + std::to_string(st.weak));
        snprintf(line, sizeof line, "%llu full, %llu steps, %llu atomic", (unsigned long long)g_calls[GMOD_GCT_FULLGC],
                 (unsigned long long)g_calls[GMOD_GCT_STEP], (unsigned long long)g_calls[GMOD_GCT_ATOMIC]);
        expect(g_calls[GMOD_GCT_FULLGC] == 1 && g_phase[GMOD_GCT_FULLGC] >= g_phase[GMOD_GCT_ATOMIC] && g_calls[GMOD_GCT_STEP] == 0,
               std::string("a full collection is timed once as a whole, its atomic phase inside it, and is not counted as a step: ") + line);
        lua_close(L);
    }
    {
        // incremental steps: each part timed, the parts inside the steps, results unchanged
        // the finalizer count (third number) is left out: LuaJIT 2.1 seeds each state's string hash
        // at random, which moves the collector's pacing, so how many finalizers have run by the end
        // differs between two untimed runs as well
        auto computed = [](const std::string& s) { return s.substr(0, s.rfind(' ')); };
        std::string plain = StepWorkload(false), timed = StepWorkload(true);
        uint64_t parts = g_phase[GMOD_GCT_PROPAGATE] + g_phase[GMOD_GCT_SWEEPSTR] + g_phase[GMOD_GCT_SWEEP] +
                         g_phase[GMOD_GCT_FINALIZE] + g_phase[GMOD_GCT_ATOMIC], steps = g_phase[GMOD_GCT_STEP];
        bool finalized = std::stoll(timed.substr(timed.rfind(' ') + 1)) > 0;
        expect(computed(plain) == computed(timed) && plain.rfind("error", 0) != 0 && finalized, "same results with the step timers on, finalizers run: " + timed);
        bool each = g_calls[GMOD_GCT_STEP] > 0 && g_phase[GMOD_GCT_PROPAGATE] > 0 && g_phase[GMOD_GCT_SWEEPSTR] > 0 &&
                    g_phase[GMOD_GCT_SWEEP] > 0 && g_phase[GMOD_GCT_FINALIZE] > 0 && g_calls[GMOD_GCT_ATOMIC] > 0 && g_calls[GMOD_GCT_FULLGC] == 0;
        snprintf(line, sizeof line, "%llu steps, %llu atomic; parts %.2f M ticks of %.2f M in the steps (%.0f%%)",
                 (unsigned long long)g_calls[GMOD_GCT_STEP], (unsigned long long)g_calls[GMOD_GCT_ATOMIC], parts / 1e6, steps / 1e6, steps ? 100.0 * parts / steps : 0.0);
        expect(each && parts <= steps && parts * 10 >= steps * 7, std::string("every part of a step timed, the parts within the step total: ") + line);
    }

    // 3. JIT monitor: a closure in a loop (FNEW is not compiled) aborts until blacklisted
    {
        lua_State* L = luaL_newstate();
        luaL_openlibs(L);
        g_nAborts = g_blacklisted = 0;
        gmod_set_jitabort(OnAbort);
        const char* chunk = "local n = 0\nfor i = 1, 200000 do local f = function() return i end n = n + 1 end";
        luaL_loadbuffer(L, chunk, strlen(chunk), "=jitcase");
        lua_pcall(L, 0, 0, 0);
        gmod_set_jitabort(nullptr);
        bool where = g_nAborts > 0 && !strcmp(g_aborts[0].chunk, "=jitcase") && g_aborts[0].line == 2;
        snprintf(line, sizeof line, "%d aborts reported, first at %s:%d reason %d, %d blacklisted", g_nAborts,
                 g_nAborts ? g_aborts[0].chunk : "-", g_nAborts ? g_aborts[0].line : 0, g_nAborts ? g_aborts[0].reason : -1, g_blacklisted);
        expect(where && g_aborts[0].reason == 7 && g_blacklisted > 0, line);   // 7 = NYIBC

        luaL_dostring(L, "local n = 0 for i = 1, 100000 do n = n + i end");
        GmodJitState j0; gmod_jitstate(L, &j0);
        luaL_dostring(L, "jit.flush()");
        GmodJitState j1; gmod_jitstate(L, &j1);
        snprintf(line, sizeof line, "JIT %s, %u traces, then flush: %u traces, %u flushes; maxtrace %d, hotloop %d",
                 j0.on ? "on" : "off", j0.alive, j1.alive, j1.flushes, j1.maxtrace, j1.hotloop);
        expect(j0.on && j0.alive > 0 && j1.alive == 0 && j1.flushes == j0.flushes + 1 && j1.maxtrace > 0, line);
        lua_close(L);
    }
    printf("step 5: %s\n", bad ? "FAIL" : "PASS");
    return bad;
}
}
