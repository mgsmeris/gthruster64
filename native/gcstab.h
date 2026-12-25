// Offline tests of the collector changes for steady frame times (docs/lua-stability-plan.md,
// steps 1 to 3). Included by vmdiff.cpp after gcport.h; part of vmdiff.exe.
//   Udata: userdata kept off the finalizer walk. Random programs of creating, retyping,
//      dropping, resurrecting and collecting userdata run in the stock VM and in ours through
//      the C API; which finalizers run, and in which order, must be equal. The walk's time is
//      measured with hundreds of thousands of userdata and a large heap.
#pragma once
#include "gcport.h"
#include <algorithm>
#include <random>

namespace gcstab
{
struct Fns : gcport::Fns
{
    void* (*touserdata)(lua_State*, int);
    void (*pushnil)(lua_State*);
    void (*rawset)(lua_State*, int);
    void (*pushstring)(lua_State*, const char*);
    int (*getmetatable)(lua_State*, int);
};

static Fns Linked()
{
    Fns f{};
    static_cast<gcport::Fns&>(f) = gcport::Linked();
    f.touserdata = lua_touserdata; f.pushnil = lua_pushnil; f.rawset = lua_rawset; f.pushstring = lua_pushstring; f.getmetatable = lua_getmetatable;
    return f;
}

static bool Stock(HMODULE m, Fns& f)
{
    bool ok = gcport::Stock(m, f);
    auto get = [&](auto& p, const char* n) { p = reinterpret_cast<std::remove_reference_t<decltype(p)>>(GetProcAddress(m, n)); ok &= p != nullptr; };
    get(f.touserdata, "lua_touserdata"); get(f.pushnil, "lua_pushnil"); get(f.rawset, "lua_rawset");
    get(f.pushstring, "lua_pushstring"); get(f.getmetatable, "lua_getmetatable");
    return ok;
}

static double Ms(uint64_t ticks)
{
    static double perMs = []
    {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
        uint64_t t = __rdtsc();
        do QueryPerformanceCounter(&b); while (b.QuadPart - a.QuadPart < f.QuadPart / 20);
        return double(__rdtsc() - t) * 1e-3 * double(f.QuadPart) / double(b.QuadPart - a.QuadPart);
    }();
    return double(ticks) / perMs;
}

// The finalizer writes down which userdata it got. One in eleven comes back to life: it is
// stored in the table of kept userdata (stack slot 1 of the main thread keeps it reachable
// through upvalue 1), and must not be finalized a second time.
static std::vector<int> g_order;
static const Fns* g_f;
constexpr int UpOne = LUA_GLOBALSINDEX - 1;
static int OrderFin(lua_State* L)
{
    int id = *static_cast<int*>(g_f->touserdata(L, 1));
    g_order.push_back(id);
    if (id % 11 == 3) { g_f->pushvalue(L, 1); g_f->rawseti(L, UpOne, id); }
    return 0;
}

// Stack: 1 kept userdata by id, 2 plain metatable, 3 metatable with __gc, 4 metatable that
// gains a __gc in the middle and loses it later, 5 weak-valued table, 6 metatable shared by
// userdata that hold others through their environment-free payload (a table in slot 1).
static std::vector<int> OrderRun(const Fns& f, unsigned seed, int ops, bool big)
{
    g_order.clear(); g_f = &f;
    std::mt19937 r(seed);
    lua_State* L = f.newstate();
    // collections only where the program asks for them, so both VMs collect at the same points
    auto collect = [&] { f.gc(L, LUA_GCCOLLECT, 0); f.gc(L, LUA_GCSTOP, 0); };
    f.gc(L, LUA_GCSTOP, 0);
    f.createtable(L, 0, 0);
    auto finOn = [&](int mt) { f.pushvalue(L, 1); f.pushcclosure(L, OrderFin, 1); f.setfield(L, mt, "__gc"); };
    f.createtable(L, 0, 0);
    f.createtable(L, 0, 0); finOn(3);
    f.createtable(L, 0, 0);
    f.createtable(L, 0, 0); f.createtable(L, 0, 0); f.pushstring(L, "v"); f.setfield(L, -2, "__mode"); f.setmetatable(L, -2);
    int id = 0;
    std::vector<int> kept;
    auto mark = [&](int what) { g_order.push_back(-what); };
    for (int op = 0; op < ops; op++)
    {
        unsigned k = r() % 100;
        if (k < 62)
        {
            *static_cast<int*>(f.newuserdata(L, 16)) = ++id;
            unsigned t = r() % 100;
            int mt = t < 5 ? 0 : t < 60 ? 2 : t < 75 ? 3 : t < 85 ? 4 : -1;
            if (mt > 0) { f.pushvalue(L, mt); f.setmetatable(L, -2); }
            if (mt < 0)
            {   // as newproxy(true) with a __gc set afterwards: typed first, then its own metatable
                f.pushvalue(L, 2); f.setmetatable(L, -2);
                f.createtable(L, 0, 0); f.pushvalue(L, -1); f.setmetatable(L, -3);
                if (r() % 4) { f.pushvalue(L, 1); f.pushcclosure(L, OrderFin, 1); f.setfield(L, -2, "__gc"); }
                f.settop(L, -2);
            }
            if (r() % 3 == 0) { f.pushvalue(L, -1); f.rawseti(L, 5, id); }
            if (r() % 100 < 45) { f.rawseti(L, 1, id); kept.push_back(id); } else f.settop(L, 5);
        }
        else if (k < 84 && !kept.empty())
        {   // drop
            size_t i = r() % kept.size();
            f.pushnil(L); f.rawseti(L, 1, kept[i]);
            kept[i] = kept.back(); kept.pop_back();
        }
        else if (k < 97 && !kept.empty())
        {   // another metatable, or none, for an older userdata
            int which = kept[r() % kept.size()], mt = int(r() % 5);
            f.rawgeti(L, 1, which);
            if (f.touserdata(L, -1))
            {
                if (mt == 1) f.pushnil(L); else if (mt == 0) { f.createtable(L, 0, 0); if (r() % 2) { f.pushvalue(L, 1); f.pushcclosure(L, OrderFin, 1); f.setfield(L, -2, "__gc"); } } else f.pushvalue(L, mt);
                if (mt != 1 || true) f.setmetatable(L, -2);
            }
            f.settop(L, 5);
        }
        else if (k == 97 && r() % (big ? 200 : 6) == 0) finOn(4);
        else if (k == 98 && r() % (big ? 200 : 6) == 0) { f.pushnil(L); f.setfield(L, 4, "__gc"); }
        else if (k == 99 && r() % (big ? 2000 : 4) == 0)
        {
            collect(); mark(1);
            collect(); mark(2);
            // what the weak table still holds
            for (int i = 1; i <= id; i += big ? 101 : 7) { f.rawgeti(L, 5, i); if (f.touserdata(L, -1)) g_order.push_back(1000000000 + i); f.settop(L, 5); }
        }
    }
    collect(); mark(3);
    f.close(L);   // finalizes the rest
    return g_order;
}

// The same kind of program on incremental steps, on our VM only (when a step runs differs
// between VMs): the lists are checked as it goes, no userdata is finalized twice, those that
// always had a __gc are finalized by the end, those that never had one are not.
static std::string StepRun(unsigned seed, int ops)
{
    Fns f = Linked(); g_f = &f; g_order.clear();
    std::mt19937 r(seed);
    lua_State* L = luaL_newstate();
    lua_createtable(L, 0, 0); lua_createtable(L, 0, 0); lua_createtable(L, 0, 0);
    auto fin = [&](int mt) { lua_pushvalue(L, 1); lua_pushcclosure(L, OrderFin, 1); lua_setfield(L, mt, "__gc"); };
    fin(3);
    lua_createtable(L, 0, 0);   // 4: tables written to all the time, for the barriers
    enum { Never = 1, Always = 2 };
    std::vector<char> is(1, 0);
    std::vector<int> kept;
    std::string err;
    for (int op = 0; op < ops && err.empty(); op++)
    {
        unsigned k = r() % 100;
        if (k < 60)
        {
            int id = int(is.size());
            *static_cast<int*>(lua_newuserdata(L, 16)) = id;
            unsigned t = r() % 10;
            if (t < 6) { lua_pushvalue(L, 2); lua_setmetatable(L, -2); is.push_back(Never); }
            else if (t < 8) { lua_pushvalue(L, 3); lua_setmetatable(L, -2); is.push_back(Always); }
            else if (t == 8) is.push_back(Never);
            else
            {
                lua_pushvalue(L, 2); lua_setmetatable(L, -2);
                lua_createtable(L, 0, 0); lua_pushvalue(L, -1); lua_setmetatable(L, -3); fin(6); lua_settop(L, 5);
                is.push_back(Always);
            }
            if (r() % 2) { lua_rawseti(L, 1, id); kept.push_back(id); } else lua_settop(L, 4);
        }
        else if (k < 80 && !kept.empty())
        {
            size_t i = r() % kept.size();
            lua_pushnil(L); lua_rawseti(L, 1, kept[i]);
            kept[i] = kept.back(); kept.pop_back();
        }
        else if (k < 86 && !kept.empty())
        {   // another metatable: what it ends as is not predicted
            int which = kept[r() % kept.size()];
            lua_rawgeti(L, 1, which);
            if (lua_touserdata(L, -1)) { if (r() % 3) lua_pushvalue(L, 2 + int(r() % 2)); else lua_createtable(L, 0, 0); lua_setmetatable(L, -2); is[size_t(which)] = 0; }
            lua_settop(L, 4);
        }
        else if (k < 94)
        {
            lua_createtable(L, int(r() % 20), int(r() % 4));
            lua_pushfstring(L, "s%d", int(r() % 5000)); lua_rawseti(L, -2, 1);
            lua_rawseti(L, 4, 1 + int(r() % 300));
        }
        else if (k < 99) lua_gc(L, LUA_GCSTEP, int(r() % 3));
        else if (r() % 20 == 0) lua_gc(L, LUA_GCCOLLECT, 0);
        if (op % 16 == 0) if (int c = gmod_udata_check(L)) err = "list rule " + std::to_string(c) + " broken at operation " + std::to_string(op);
    }
    lua_close(L);
    std::vector<int> n(is.size());
    for (int id : g_order) n[size_t(id)]++;
    for (size_t id = 1; id < is.size() && err.empty(); id++)
        if (n[id] > 1 || (is[id] == Never && n[id]) || (is[id] == Always && !n[id]))
            err = "userdata " + std::to_string(id) + " finalized " + std::to_string(n[id]) + " times";
    return err;
}

static int StepRuns(int runs, int ops, int (*print)(const char*, ...))
{
    int bad = 0;
    for (int seed = 1; seed <= runs; seed++)
    {
        gmod_set_udmove(seed % 8 != 0);
        std::string e = StepRun(unsigned(seed), ops);
        if (!e.empty() && !bad++) print("  first failure, seed %d: %s\n", seed, e.c_str());
    }
    gmod_set_udmove(1);
    return bad;
}

// Walk time of full collections, in ms. A heap of tables objects and live Vector-like
// userdata; then per round, fresh userdata are made and dropped, and one userdata gets a
// metatable of its own which then gains a __gc (newproxy(true), as addons use it).
struct Walk { double worst, atomic; int fins; uint64_t moved, back; };
static Walk WalkRun(int tables, int live, int fresh, bool proxy, int rounds)
{
    Fns f = Linked(); g_f = &f; g_order.clear();
    lua_State* L = luaL_newstate();
    lua_createtable(L, 0, 0); lua_createtable(L, 0, 0); lua_createtable(L, tables, 0); lua_createtable(L, live, 0);
    for (int i = 1; i <= tables; i++) { lua_createtable(L, 1, 0); lua_rawseti(L, 3, i); }
    auto vec = [&] { *static_cast<int*>(lua_newuserdata(L, 16)) = 1; lua_pushvalue(L, 2); lua_setmetatable(L, -2); };
    for (int i = 1; i <= live; i++) { vec(); lua_rawseti(L, 4, i); }
    Walk w{};
    for (int k = 0; k < rounds; k++)
    {
        for (int i = 0; i < fresh; i++) { vec(); lua_settop(L, 4); }
        if (proxy)
        {
            vec(); lua_createtable(L, 0, 0); lua_pushvalue(L, -1); lua_setmetatable(L, -3);
            lua_pushvalue(L, 1); lua_pushcclosure(L, OrderFin, 1); lua_setfield(L, -2, "__gc");
            lua_settop(L, 4);
        }
        memset(gcport::g_phase, 0, sizeof gcport::g_phase);
        gmod_set_gctimer(gcport::Timer);
        lua_gc(L, LUA_GCCOLLECT, 0);
        gmod_set_gctimer(nullptr);
        w.worst = (std::max)(w.worst, Ms(gcport::g_phase[GMOD_GCT_SEPARATE]));
        w.atomic = (std::max)(w.atomic, Ms(gcport::g_phase[GMOD_GCT_ATOMIC]));
    }
    w.fins = int(g_order.size());
    GmodGcState s; gmod_gcstate(L, &s, 0);
    w.moved = s.udmoved; w.back = s.udback;
    lua_close(L);
    return w;
}

static int UdataTest(HMODULE stockDll)
{
    int bad = 0;
    auto expect = [&](bool ok, const std::string& what) { printf("  %s: %s\n", ok ? "ok" : "FAIL", what.c_str()); if (!ok) bad++; };
    printf("finalizer walk (lua-stability-plan step 1):\n");
    Fns s{}, n = Linked();
    if (!Stock(stockDll, s)) { printf("  FAIL: stock exports missing\n"); return 1; }
    int runs = 0, same = 0, sameOn = 0, firstBad = -1; size_t fins = 0;
    for (int move = 1; move >= 0; move--)
        for (unsigned seed = 1; seed <= 300; seed++)
        {
            gmod_set_udmove(move);
            auto a = OrderRun(s, seed, 3000, false), b = OrderRun(n, seed, 3000, false);
            runs++; fins += a.size();
            if (a == b) { same++; sameOn += move; } else if (firstBad < 0) firstBad = int(seed) + 1000 * move;
        }
    gmod_set_udmove(1);
    char line[240];
    snprintf(line, sizeof line, "%d of %d random programs finalize the same userdata in the same order as stock (%d with the move on, %zu events)%s%s", same, runs, sameOn, fins,
             firstBad >= 0 ? ", first difference: " : "", firstBad >= 0 ? std::to_string(firstBad).c_str() : "");
    expect(same == runs, line);
    {
        auto a = OrderRun(s, 77, 600000, true), b = OrderRun(n, 77, 600000, true);
        snprintf(line, sizeof line, "600000 operations between few collections: %zu events, %s", a.size(), a == b ? "equal to stock" : "different");
        expect(a == b && a.size() > 10000, line);
    }
    int stepBad = StepRuns(400, 8000, printf);
    expect(!stepBad, "400 programs on incremental steps: lists intact, every finalizer exactly once (" + std::to_string(stepBad) + " failed)");
    Walk plain = WalkRun(1500000, 200000, 400000, false, 3), px = WalkRun(1500000, 200000, 400000, true, 3);
    gmod_set_udmove(0);
    Walk off = WalkRun(1500000, 200000, 400000, true, 3);
    gmod_set_udmove(1);
    snprintf(line, sizeof line, "walk with 1.5 M tables, 200000 live and 400000 dead userdata: %.3f ms; with one newproxy-style __gc per cycle: %.3f ms (atomic %.3f ms); off: %.3f ms",
             plain.worst, px.worst, px.atomic, off.worst);
    expect(px.worst < 0.5 && plain.worst < 0.5 && px.fins == off.fins && px.fins == 3, line);
    printf("finalizer walk: %s\n", bad ? "FAIL" : "PASS");
    return bad;
}

// ---- step 2: pacing ----------------------------------------------------------------------
// Four ways to allocate, run in frames. setup() makes the live heap, frame(i) is one frame.
struct Pattern { const char* name; int frames; const char* lua; };
// Every object made is stored somewhere (ring), so the JIT cannot leave it out.
static const Pattern g_patterns[] = {
    { "steady small tables", 6000,
      "local live, ring = {}, {} for i = 1, 120000 do live[i] = {i, n = 'e' .. (i % 3000)} end\n"
      "local s = 0\n"
      "function frame(f) for i = 1, 700 do local t = {i, f, x = i} ring[i % 64 + 1] = t s = s + #('k' .. (i + f) % 9000) + t.x end\n"
      " local j = f * 37 % 120000 + 1 live[j] = {f, n = 'r'} return s end" },
    { "bursts", 6000,
      "local live, ring = {}, {} for i = 1, 120000 do live[i] = {i, n = i} end\n"
      "local s = 0\n"
      "function frame(f) local n = f % 60 == 0 and 40000 or 150 for i = 1, n do local t = {i, f, {i}} ring[i % 64 + 1] = t s = s + #t end\n"
      " local j = f * 37 % 120000 + 1 live[j] = {f, n = f} return s end" },
    { "large live heap, little garbage", 12000,
      "local live, ring = {}, {} for i = 1, 900000 do live[i] = {i, n = i} end\n"
      "local s = 0\n"
      "function frame(f) for i = 1, 450 do local t = {i, f, x = i} ring[i % 64 + 1] = t s = s + t.x end\n"
      " for i = 1, 20 do local j = (f * 20 + i) * 37 % 900000 + 1 live[j] = {f, n = f} end return s end" },
    { "growing heap, dropped every 1500", 12000,
      "local live, ring, s = {}, {}, 0\n"
      "function frame(f) if f % 1500 == 0 then live = {} end for i = 1, 400 do local t = {i, f, x = i} ring[i % 64 + 1] = t"
      " if i % 2 == 0 then live[#live + 1] = t end s = s + t.x end return s + #live end" },
};

// A state shaped like a client's on a large server: several hundred thousand tables, strings and
// userdata, and large tables. Most frames allocate little; every 97th is one long Lua call that
// computes and allocates (in game a 136 ms hook had 33 ms of sweeping in it), and every 400th drops
// large tables and strings at once. The second one's long calls allocate more than the collector
// plans for a whole phase, so the bound on the heap decides there.
#define GCSTAB_SERVER(calls, inner) \
    "local live, ring, ud, big, drop, proto = {}, {}, {}, {}, {}, newproxy(true)\n" \
    "for i = 1, 350000 do live[i] = {i, n = 'ent' .. (i % 120000)} end\n" \
    "for i = 1, 60000 do ud[i] = newproxy(proto) end\n" \
    "for b = 1, 8 do local t = {} for i = 1, 100000 do t[i] = i end big[b] = t end\n" \
    "local s = 0\n" \
    "local function work(n, f, m) for i = 1, n do local t = {i, f, x = {i}} ring[i % 512 + 1] = t\n" \
    "  for k = 1, m do s = (s * 31 + k) % 1000003 end\n" \
    "  s = s + #('k' .. (i * 7 + f) % 50000) + t.x[1] if i % 8 == 0 then ring[600 + i % 64] = newproxy(proto) end end end\n" \
    "function frame(f) if f % 97 == 0 then work(" calls ", f, " inner ") else work(250, f, 0) end\n" \
    "  if f % 400 == 1 then for i = 1, 300 do local t = {} for k = 1, 9000 do t[k] = k end drop[i] = t end\n" \
    "    for i = 301, 308 do drop[i] = string.rep('x', 1000000 + f + i) end\n" \
    "  elseif f % 400 == 41 then for i = 1, 308 do drop[i] = nil end end\n" \
    "  local j = f * 37 % 350000 + 1 live[j] = {f, n = 'r' .. f} return s end"
static const Pattern g_servers[] = {
    { "large server, long calls", 6000, GCSTAB_SERVER("60000", "300") },
    { "large server, calls over the plan", 6000, GCSTAB_SERVER("250000", "0") },
};

struct Paced
{
    double total, worstStep, worstFrame, atomic, wall, steps99;
    uint64_t peak, end; uint32_t cycles, held, over1, over05;
    double result, work;
    double longest, longGc, shortGc;   // the longest frame; worst collector time in a frame over and under 16 ms
};
static struct { uint64_t step, atomic, stepAtomic, worstStep, frame, peak; } g_pc;
static void PaceTimer(lua_State* L, int phase, uint64_t t)
{
    if (phase == GMOD_GCT_ATOMIC) { g_pc.atomic = (std::max)(g_pc.atomic, t); g_pc.stepAtomic += t; return; }
    if (phase != GMOD_GCT_STEP && phase != GMOD_GCT_FULLGC) return;
    uint64_t rest = t - (std::min)(t, g_pc.stepAtomic);
    g_pc.stepAtomic = 0;
    g_pc.step += t; g_pc.frame += rest; g_pc.worstStep = (std::max)(g_pc.worstStep, rest);
    GmodGcState s; gmod_gcstate(L, &s, 0);
    g_pc.peak = (std::max)(g_pc.peak, s.total);
}

// Times leave the atomic phase out of "step" and "frame" (it cannot be split) and in "total".
static Paced PaceRun(const Pattern& p, bool on)
{
    gmod_set_gcpace(on, 1.0 / Ms(1));
    g_pc = {};
    Paced r{};
    lua_State* L = luaL_newstate();
    luaL_openlibs(L);
    if (luaL_dostring(L, p.lua)) { printf("  %s\n", lua_tostring(L, -1)); return r; }
    lua_gc(L, LUA_GCCOLLECT, 0);
    GmodGcState s0, s; gmod_gcstate(L, &s0, 0);
    gmod_set_gctimer(PaceTimer);
    std::vector<uint64_t> frames;
    uint64_t t0 = __rdtsc();
    for (int f = 1; f <= p.frames; f++)
    {
        gmod_gcframe();
        g_pc.frame = 0;
        const uint64_t tf = __rdtsc();
        lua_getglobal(L, "frame"); lua_pushinteger(L, f);
        if (lua_pcall(L, 1, 1, 0)) { printf("  %s\n", lua_tostring(L, -1)); break; }
        r.result = lua_tonumber(L, -1); lua_settop(L, 0);
        const double len = Ms(__rdtsc() - tf);
        r.longest = (std::max)(r.longest, len);
        double& gc = len > 16 ? r.longGc : r.shortGc;
        gc = (std::max)(gc, Ms(g_pc.frame));
        gmod_gcstate(L, &s, 0);
        g_pc.peak = (std::max)(g_pc.peak, s.total);
        frames.push_back(g_pc.frame);
        r.over1 += Ms(g_pc.frame) >= 1.0; r.over05 += Ms(g_pc.frame) >= 0.5;
    }
    r.wall = Ms(__rdtsc() - t0);
    gmod_set_gctimer(nullptr);
    std::sort(frames.begin(), frames.end());
    r.worstFrame = Ms(frames.back()); r.steps99 = Ms(frames[frames.size() * 99 / 100]);
    r.total = Ms(g_pc.step); r.worstStep = Ms(g_pc.worstStep); r.atomic = Ms(g_pc.atomic);
    r.peak = g_pc.peak; r.cycles = s.cycles - s0.cycles; r.held = s.held; r.end = s.total; r.work = double(s.work - s0.work);
    lua_close(L);
    gmod_set_gcpace(0, 0);
    return r;
}

// Large tables are marked in parts with the pacing on, while the program goes on changing
// them. Everything that moves a value within such a table, against a copy that holds plain
// numbers: a value the collector missed is freed, reused and no longer has its number (or
// trips an assertion in obj\gcassert.exe).
static const char g_bigTables[] =
    "local seed, rounds = ...\n"
    "math.randomseed(seed) local R, ins, rem = math.random, table.insert, table.remove\n"
    "local t, s, h, hs, id, junk = {}, {}, {}, {}, 0, {}\n"
    "local function new() id = id + 1 return {id = id, x = {id}}, id end\n"
    "for i = 1, 6000 do t[i], s[i] = new() h['k' .. i], hs['k' .. i] = new() h[i * 1000003], hs[i * 1000003] = new() end\n"
    // never changed again: no second traversal in the atomic phase makes up for a missed slot
    "local fa, fh, fs = {}, {}, {} for i = 1, 9000 do fa[i], fs[i] = new() fh['f' .. i] = {id = i, x = {i}} end\n"
    "local q = {}\n"
    "for r = 1, rounds do\n"
    // a table that becomes empty and shrinks on its next new key
    "  if r % 211 == 0 then for i = 1, 6000 do q[i] = {i} end elseif r % 211 == 60 then for i = 1, 6000 do q[i] = nil end q['x' .. r] = {r} end\n"
    "  local k = R(1, 9) local n = #s\n"
    "  if k == 1 then local p = R(1, n) local v, d = new() ins(t, p, v) ins(s, p, d)\n"
    "  elseif k == 2 then local p = R(1, n) rem(t, p) rem(s, p)\n"
    "  elseif k == 3 then for c = 1, 20 do local a, b = R(1, n), R(1, n) t[a], t[b] = t[b], t[a] s[a], s[b] = s[b], s[a] end\n"
    "  elseif k == 4 then local a, b = R(1, n), R(1, n) t[a] = t[b] s[a] = s[b]\n"
    "  elseif k == 5 then for c = 1, 10 do local a, b = 'k' .. R(1, 6000), 'k' .. R(1, 6000) h[a], h[b] = h[b], h[a] hs[a], hs[b] = hs[b], hs[a] end\n"
    "  elseif k == 6 then local a, b = R(1, 6000) * 1000003, 'n' .. R(1, 40000) h[b] = h[a] hs[b] = hs[a] h[a], hs[a] = nil, nil\n"
    "  elseif k == 7 then for c = 1, 5 do t[#s + 1], s[#s + 1] = new() end\n"
    "  elseif k == 8 then local a = 'k' .. R(1, 6000) h[a], hs[a] = new()\n"
    "  else for c = 1, 30 do junk[R(1, 50)] = {c, {r}} end end\n"
    "  if r % 4 == 0 then collectgarbage('step', 0) end\n"
    "  if r % 2000 == 0 then\n"
    "    for i = 1, #s do if t[i].id ~= s[i] or t[i].x[1] ~= s[i] then return 'array slot ' .. i .. ' wrong in round ' .. r end end\n"
    "    for i = 1, 9000 do if fa[i].id ~= fs[i] or fa[i].x[1] ~= fs[i] or fh['f' .. i].id ~= i or fh['f' .. i].x[1] ~= i then return 'fixed slot ' .. i .. ' wrong in round ' .. r end end\n"
    "    for a, b in pairs(hs) do if h[a].id ~= b or h[a].x[1] ~= b then return 'hash key ' .. a .. ' wrong in round ' .. r end end\n"
    "  end\n"
    "end\n"
    "return 'ok'";

static int BigTableRuns(int runs, int rounds)
{
    int bad = 0;
    gmod_set_gcpace(1, 1.0 / Ms(1));
    for (int seed = 1; seed <= runs; seed++)
    {
        lua_State* L = luaL_newstate();
        luaL_openlibs(L);
        if (seed % 3 == 0) luaL_dostring(L, "jit.off()");
        luaL_loadstring(L, g_bigTables); lua_pushinteger(L, seed); lua_pushinteger(L, rounds);
        std::string r = lua_pcall(L, 2, 1, 0) ? std::string("error: ") + lua_tostring(L, -1) : lua_tostring(L, -1);
        if (r != "ok" && !bad++) printf("  first failure, seed %d: %s\n", seed, r.c_str());
        lua_close(L);
    }
    gmod_set_gcpace(0, 0);
    return bad;
}

// collectgarbage as documented, the pacing on or off.
static std::string GcApi(bool on)
{
    gmod_set_gcpace(on, 1.0 / Ms(1));
    lua_State* L = luaL_newstate();
    luaL_openlibs(L);
    int err = luaL_dostring(L,
        "local out = {} local function p(...) for i = 1, select('#', ...) do out[#out + 1] = tostring((select(i, ...))) end end\n"
        "local live = {} for i = 1, 100000 do live[i] = {i} end\n"
        "p(collectgarbage('collect')) local base = collectgarbage('count') p(base > 5000 and base < 12000)\n"
        // step: returns true when a cycle ends; about as many steps as the stock size needs
        "local n = 0 repeat n = n + 1 until collectgarbage('step', 1) p(n > 1000 and n < 6000)\n"
        "n = 0 repeat n = n + 1 until collectgarbage('step', 100000) p(n == 1)\n"
        "p(math.abs(collectgarbage('count') - base) < 100)\n"
        // stop and restart
        "local ring = {} local function fill(k) for i = 1, k do ring[i % 8 + 1] = {i, {i}} end end\n"
        "collectgarbage('stop') p(collectgarbage('isrunning')) local a = collectgarbage('count') fill(400000)\n"
        "p(collectgarbage('count') - a > 40000) collectgarbage('restart') p(collectgarbage('isrunning')) fill(2000000)\n"
        "p(collectgarbage('count') < 80000) collectgarbage()\n"
        // the previous values come back; other values run the stock rule, the defaults the pacing again
        "p(collectgarbage('setpause', 400), collectgarbage('setstepmul', 400)) collectgarbage()\n"
        "local top = 0 for i = 1, 4000 do fill(100) top = math.max(top, collectgarbage('count')) end p(top > 3.5 * base and top < 5.5 * base)\n"
        "p(collectgarbage('setpause', 200), collectgarbage('setstepmul', 200)) collectgarbage()\n"
        "top = 0 for i = 1, 4000 do fill(100) top = math.max(top, collectgarbage('count')) end p(top > 1.8 * base and top < 3.5 * base)\n"
        "return table.concat(out, ' ')");
    std::string r = std::string(err ? "error: " : "") + lua_tostring(L, -1);
    lua_close(L);
    gmod_set_gcpace(0, 0);
    return r;
}

// Switched on while a cycle runs (the module does, at the first client Lua call): the first
// paced steps must not be charged with the whole heap.
// The string table is halved in parts at the end of a sweep, while the program goes on making and finding strings. Kept strings
// must stay the one object their text names (a table finds them by it), also those that share a hash: in every second run some of
// those are made while the halving is under way, which puts the table on its second hash.
static const char g_strings[] =
    "math.randomseed(...) local R = math.random\n"
    "local kept, many = {}, nil\n"
    "local function same(i) return string.rep('a', 24) .. string.format('%06d', i) .. string.rep('b', 24) end\n"
    "for i = 1, 4000 do kept['kept string ' .. i] = i end\n"
    "function fill(round) many = {} for i = 1, 140000 do many[i] = round .. ' of many ' .. i end end\n"
    "function drop() many = nil end\n"
    "function use(n, collide)\n"
    "  local bad = 0\n"
    "  for k = 1, 60 do\n"
    "    local i = R(1, 4000) if kept['kept string ' .. i] ~= i then bad = bad + 1 end\n"
    "    local junk = 'new ' .. n .. ' ' .. k if kept[junk] then bad = bad + 1 end\n"
    "  end\n"
    "  local i = R(1, 4000) kept['kept string ' .. i] = nil kept['kept string ' .. i] = i\n"
    "  if collide then for k = 1, 60 do kept[same(k)] = -k end end\n"
    "  for k = 1, 60 do local v = kept[same(k)] if v and v ~= -k then bad = bad + 1 end end\n"
    "  return bad\n"
    "end\n"
    "function all() local n = 0 for i = 1, 4000 do if kept['kept string ' .. i] == i then n = n + 1 end end return n end\n";

#ifdef GCSTAB_STRCHECK   // the build with assertions
extern "C" int gmod_strcheck(lua_State* L);
#else
static int gmod_strcheck(lua_State*) { return 0; }
#endif

// `begin` and `between`: for a worker that takes steps of the state between two calls.
static int StringTableRuns(int runs, void (*begin)(lua_State*) = nullptr, void (*between)() = nullptr)
{
    int failed = 0;
    for (int run = 1; run <= runs; run++)
    {
        gmod_set_gcpace(1, 1.0 / Ms(1));
        lua_State* L = luaL_newstate();
        luaL_openlibs(L);
        if (run / 2 % 2) luaJIT_setmode(L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF);
        if (begin) begin(L);
        bool ok = luaL_loadstring(L, g_strings) == 0;
        lua_pushinteger(L, run);
        ok = ok && lua_pcall(L, 1, 0, 0) == 0;
        auto call = [&](const char* function, int argument, bool flag)
        {
            lua_getglobal(L, function); lua_pushinteger(L, argument); lua_pushboolean(L, flag);
            ok = ok && lua_pcall(L, 2, 1, 0) == 0;
            const int result = static_cast<int>(lua_tointeger(L, -1));
            lua_settop(L, 0);
            return result;
        };
        int seen = 0, wrong = 0, grown = 0, collected = 0;
        bool closing = false;   // every fourth run ends, and the state is closed, in the middle of a halving
        GmodGcState s{};
        for (int round = 1; round <= 2 && ok; round++)
        {
            call("fill", round, false);
            gmod_gcstate(L, &s, 0);
            const uint32_t full = s.strmask;
            call("drop", 0, false);
            for (int n = 0; n < 200000 && ok && s.strmask >= full && !closing; n++)
            {
                if (n % 4 == 0) gmod_gcframe();
                wrong += call("use", n, run % 2 == 0 && round == 2 && s.strhalving != 0);
                if (between) between();
                gmod_gcstate(L, &s, 0);
                seen += s.strhalving;
                if (s.strhalving && seen % 16 == 1) wrong += gmod_strcheck(L);
                if (s.strhalving && round == 1 && seen >= 3 && run % 3 == 1)   // it grows, or is collected in full, half way
                {
                    call("fill", 100 + run, false);
                    grown++;
                    wrong += gmod_strcheck(L);
                    call("drop", 0, false);
                    gmod_gcstate(L, &s, 0);
                }
                if (s.strhalving && round == 2 && seen % 8 == 5 && run % 3 == 2) { lua_gc(L, LUA_GCCOLLECT, 0); collected++; gmod_gcstate(L, &s, 0); }
                closing = run % 4 == 1 && round == 2 && s.strhalving != 0;
            }
            ok = ok && (closing || s.strmask < full);
            if (run % 3 == 0) lua_gc(L, LUA_GCCOLLECT, 0);
        }
        wrong += gmod_strcheck(L);
        ok = ok && wrong == 0 && seen > 0 && (run % 3 != 1 || grown) && (closing || call("all", 0, false) == 4000);
        if (!ok) { failed++; printf("  string table run %d: %d wrong, halving seen %d times, grown %d and collected %d times half way\n", run, wrong, seen, grown, collected); }
        lua_close(L);
        gmod_set_gcpace(0, 0);
    }
    return failed;
}

static bool PaceMidCycle(std::string& what)
{
    gmod_set_gcpace(0, 0);
    lua_State* L = luaL_newstate();
    luaL_openlibs(L);
    luaL_dostring(L, "jit.off() live = {} for i = 1, 300000 do live[i] = {i} end collectgarbage() for i = 1, 300000 do live[i % 100 + 1] = {i} end");
    GmodGcState s; int n = 0;
    do { lua_createtable(L, 4, 0); lua_pop(L, 1); gmod_gcstate(L, &s, 0); } while (s.state != 1 && ++n < 10000000);
    const int state = s.state;
    gmod_set_gcpace(1, 1.0 / Ms(1));
    uint64_t last = s.work, worst = 0; const uint32_t c0 = s.cycles;
    for (n = 0; s.cycles == c0 && s.state == 1 && n < 10000000; n++)
    {
        if (n % 1000 == 0) gmod_gcframe();
        lua_createtable(L, 4, 0); lua_pop(L, 1); gmod_gcstate(L, &s, 0);
        if (s.state == 1 && s.work - last > worst) worst = s.work - last;
        last = s.work;
    }
    lua_close(L);
    gmod_set_gcpace(0, 0);
    what = "switched on in the middle of a cycle: worst step " + std::to_string(worst) + " units";
    return state == 1 && worst > 0 && worst < 100000;
}

static int PaceTest()
{
    int bad = 0;
    auto expect = [&](bool ok, const std::string& what) { printf("  %s: %s\n", ok ? "ok" : "FAIL", what.c_str()); if (!ok) bad++; };
    printf("collector pacing (lua-stability-plan step 2), best of 3 runs:\n");
    {
        std::string off = GcApi(false), on = GcApi(true);
        expect(off == on && off == "0 true true true true false true true true 200 200 true 400 400 true", "collectgarbage: stock " + off + ", paced " + on);
        std::string mid; bool midOk = PaceMidCycle(mid); expect(midOk, mid);
        int big = BigTableRuns(40, 40000);
        expect(!big, "40 programs changing large tables while they are marked in parts (" + std::to_string(big) + " failed)");
        int strings = StringTableRuns(12);
        expect(!strings, "12 programs using strings while their table is halved in parts (" + std::to_string(strings) + " failed)");
    }
    for (const Pattern& p : g_patterns)
    {
        Paced best[2]{};
        for (int rep = 0; rep < 3; rep++)
            for (int on = 0; on < 2; on++)
            {
                Paced r = PaceRun(p, on != 0);
                Paced& b = best[on];
                if (!rep) { b = r; continue; }
                b.total = (std::min)(b.total, r.total); b.worstStep = (std::min)(b.worstStep, r.worstStep);
                b.worstFrame = (std::min)(b.worstFrame, r.worstFrame); b.steps99 = (std::min)(b.steps99, r.steps99);
                b.atomic = (std::min)(b.atomic, r.atomic); b.wall = (std::min)(b.wall, r.wall);
                b.over1 = (std::min)(b.over1, r.over1); b.over05 = (std::min)(b.over05, r.over05);
                b.peak = (std::max)(b.peak, r.peak);
            }
        for (int on = 0; on < 2; on++)
        {
            const Paced& r = best[on];
            printf("  %-32s %s total %7.1f ms, run %7.1f ms, frame worst %5.2f 99%% %5.2f ms (>=0.5: %u, >=1: %u), step worst %5.2f ms, atomic %5.2f ms, peak %6.1f MB, %u cycles, %.0f M units, %u held\n",
                   on ? "" : p.name, on ? "paced" : "stock", r.total, r.wall, r.worstFrame, r.steps99, r.over05, r.over1, r.worstStep, r.atomic, r.peak / 1048576.0, r.cycles, r.work / 1e6, r.held);
        }
        const Paced &a = best[0], &b = best[1];
        char line[200];
        snprintf(line, sizeof line, "%s: same result, work %+.1f%%, time %+.1f%%, peak heap %+.1f%%", p.name, 100 * (b.work / a.work - 1), 100 * (b.total / a.total - 1), 100 * (double(b.peak) / double(a.peak) - 1));
        // the work is counted, not timed: the machine's other load does not move it
        expect(a.result == b.result && b.work < a.work * 1.05 && b.peak < a.peak * 5 / 4, line);
    }
    // At a high priority, so that a step interrupted by the machine's other load (15 to 30 ms at a
    // time) does not count as one that took long.
    const int priority = GetThreadPriority(GetCurrentThread());
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    for (const Pattern& p : g_servers)
    {
        Paced best[2]{};
        for (int rep = 0; rep < 3; rep++)
            for (int on = 0; on < 2; on++)
            {
                Paced r = PaceRun(p, on != 0);
                Paced& b = best[on];
                if (!rep) { b = r; continue; }
                b.total = (std::min)(b.total, r.total); b.worstStep = (std::min)(b.worstStep, r.worstStep);
                if (r.longGc < b.longGc) { b.longGc = r.longGc; b.longest = r.longest; }
                b.shortGc = (std::min)(b.shortGc, r.shortGc); b.peak = (std::max)(b.peak, r.peak);
            }
        for (int on = 0; on < 2; on++)
            printf("  %-32s %s total %7.1f ms, worst in a long frame %6.2f of %5.1f ms, in a short one %5.2f ms, step worst %5.2f ms, atomic %5.2f ms, peak %6.1f MB, %u cycles, %u held\n",
                   on ? "" : p.name, on ? "paced" : "stock", best[on].total, best[on].longGc, best[on].longest, best[on].shortGc, best[on].worstStep, best[on].atomic, best[on].peak / 1048576.0, best[on].cycles, best[on].held);
        const Paced &a = best[0], &b = best[1];
        char line[240];
        snprintf(line, sizeof line, "%s: same result, %.0f%% of a long frame, worst step %.2f ms, work %+.1f%%, peak heap %+.1f%%", p.name, 100 * b.longGc / b.longest, b.worstStep, 100 * (b.work / a.work - 1), 100 * (double(b.peak) / double(a.peak) - 1));
        const bool frames = &p != &g_servers[0] || b.longGc < b.longest * 0.15;   // over the plan, the heap's bound decides
        expect(a.result == b.result && frames && b.worstStep < 1.5 && b.work < a.work * 1.05 && b.peak < a.peak * 7 / 5, line);
    }
    SetThreadPriority(GetCurrentThread(), priority);
    printf("collector pacing: %s\n", bad ? "FAIL" : "PASS");
    return bad;
}

// obj\gcassert.exe: on a VM with assertions, which abort the process when one fails.
static int AssertTests()
{
    int bad = StepRuns(300, 8000, printf);
    printf("userdata programs on incremental steps: %d failed\n", bad);
    int big = BigTableRuns(30, 20000);
    printf("large tables marked in parts: %d failed\n", big);
    int strings = StringTableRuns(6);
    printf("string table halved in parts: %d failed\n", strings);
    gmod_set_gcpace(1, 1.0 / Ms(1));
    int paced = StepRuns(100, 8000, printf);
    gmod_set_gcpace(0, 0);
    printf("userdata programs with the pacing on: %d failed\n", paced);
    return bad + big + strings + paced;
}

static int Test(HMODULE stockDll)
{
    int bad = 0;
    bad += UdataTest(stockDll);
    bad += PaceTest();
    return bad;
}
}
