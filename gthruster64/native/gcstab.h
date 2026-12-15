// Offline tests of the collector changes for steady frame times (docs/lua-stability-plan.md,
// steps 1 to 3). Included by vmdiff.cpp after gcport.h; part of vmdiff.exe.
//   Udata: userdata kept off the finalizer walk. Random programs of creating, retyping,
//      dropping, resurrecting and collecting userdata run in the stock VM and in ours through
//      the C API; which finalizers run, and in which order, must be equal. The walk's time is
//      measured with hundreds of thousands of userdata and a large heap.
#pragma once
#include "gcport.h"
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

// obj\gcassert.exe: on a VM with assertions, which abort the process when one fails.
static int AssertTests()
{
    int bad = StepRuns(300, 8000, printf);
    printf("userdata programs on incremental steps: %d failed\n", bad);
    return bad;
}

static int Test(HMODULE stockDll)
{
    int bad = 0;
    bad += UdataTest(stockDll);
    return bad;
}
}
