// Traces stitched around C functions, when what they are stitched to goes away under them: cont_stitch (vm_x64.dasc) enters the next
// trace at an address kept in the previous one, and a Lua stack can hold that previous trace long after jit.flush() has freed all
// machine code. In every program a C function flushes, collects or does both at a chosen call, directly, as a metamethod or in a
// coroutine that yields and is resumed later; the result must be the interpreter's. Included by vmdiff.cpp and by gcassert.cpp (the
// same on a VM with LuaJIT's assertions).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>

namespace stitchtest
{
enum Action { Nothing, Flush, Collect, FlushAndCollect, FlushAndCompileOthers, ActionCount };

struct Plan
{
    Action action;
    int atCall;             // of act(), counted from 1
    int calls;
};
inline Plan g_plan;
inline uint64_t g_stitches;

inline void CallGlobal(lua_State* L, const char* library, const char* function)
{
    lua_getglobal(L, library);
    lua_getfield(L, -1, function);
    lua_call(L, 0, 0);
    lua_pop(L, 1);
}
inline void TakeAction(lua_State* L)
{
    const bool flush = g_plan.action == Flush || g_plan.action == FlushAndCollect || g_plan.action == FlushAndCompileOthers;
    const bool collect = g_plan.action == Collect || g_plan.action == FlushAndCollect;
    if (flush) CallGlobal(L, "jit", "flush");
    if (collect) lua_gc(L, LUA_GCCOLLECT, 0);
    if (g_plan.action != FlushAndCompileOthers) return;
    for (int n = 0; n < 12; n++)        // new traces take the numbers and the memory of those that are gone
    {
        luaL_loadstring(L, "local s = 0 for i = 1, 100 do s = s + act(i) end return s");
        lua_call(L, 0, 0);
    }
    lua_gc(L, LUA_GCCOLLECT, 0);
}

// act(n, ...) returns n and what follows it, and does what is planned when its time has come.
inline int Act(lua_State* L)
{
    if (++g_plan.calls == g_plan.atCall) TakeAction(L);
    return lua_gettop(L);
}
// object[key]: the key, as a C metamethod.
inline int ActIndex(lua_State* L)
{
    if (++g_plan.calls == g_plan.atCall) TakeAction(L);
    return 1;
}
// Yields at the chosen call; whoever resumes the coroutine does the rest.
inline int ActOrYield(lua_State* L)
{
    if (++g_plan.calls == g_plan.atCall) return lua_yield(L, lua_gettop(L));
    return lua_gettop(L);
}
inline int ActNow(lua_State* L)
{
    TakeAction(L);
    return 0;
}

struct Program { const char* name; const char* text; };
inline constexpr Program Programs[] =
{
    { "a call in a loop", "local s = 0 for i = 1, 300 do s = s + act(i) s = s * 3 % 1000003 end return s" },
    { "three calls one after the other", "local s = 0 for i = 1, 200 do s = s + act(i) s = s + act(s % 7) s = (s + act(2)) % 1000003 end return s" },
    { "all results in a table", "local s = 0 for i = 1, 200 do local t = { act(i, s, i) } s = (s + #t * t[2] + t[3]) % 1000003 end return s" },
    { "changing numbers of results", "local s = 0 for i = 1, 300 do s = s + select('#', act(i)) s = s + select('#', act(i, i % 5 == 0 and i or nil, s)) end return s" },
    { "a metamethod", "local s = 0 for i = 1, 300 do s = (s * 5 + object[i]) % 1000003 end return s" },
    { "a function of its own", "local function f(i) local a = act(i) return a + act(a) end local s = 0 for i = 1, 200 do s = (s * 5 + f(i)) % 1000003 end return s" },
    { "a coroutine that waits in the call",
      "local co = coroutine.create(function() local s = 0 for i = 1, 300 do s = s + actoryield(i) s = s * 3 % 1000003 end return s end)\n"
      "local _, v = coroutine.resume(co)\n"
      "if coroutine.status(co) == 'suspended' then now() for i = 1, 100 do act(i) end _, v = coroutine.resume(co, v) end\n"
      "return v" },
    { "two coroutines in the same trace",
      "local function body() local s = 0 for i = 1, 300 do s = s + actoryield(i, s) s = s * 3 % 1000003 end return s end\n"
      "local co, v = coroutine.create(body)\n"
      "local _, a, b = coroutine.resume(co)\n"
      "v = body()\n"
      "if coroutine.status(co) == 'suspended' then now() v = v + body() _, a = coroutine.resume(co, a, b) end\n"
      "return v + a" },
};
inline void CountStitches(const GmodJitEvent* e) { g_stitches += e->kind == GMOD_JE_STITCH; }

inline std::string Run(const Program& program, Plan plan, bool compiled)
{
    lua_State* L = luaL_newstate();
    luaL_openlibs(L);
    lua_register(L, "act", Act);
    lua_register(L, "actoryield", ActOrYield);
    lua_register(L, "now", ActNow);
    lua_newuserdata(L, 8);
    lua_createtable(L, 0, 1);
    lua_pushcfunction(L, ActIndex);
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
    lua_setglobal(L, "object");
    if (!compiled) CallGlobal(L, "jit", "off");
    g_plan = plan;
    std::string result;
    if (luaL_dostring(L, program.text)) result = std::string("error: ") + lua_tostring(L, -1);
    else result = lua_tostring(L, -1) ? lua_tostring(L, -1) : "no number";
    lua_close(L);
    return result;
}

// Every call from the one before the loop is hot to well after everything is stitched, then a few late ones.
inline int Test()
{
    int bad = 0, runs = 0;
    g_stitches = 0;
    gmod_set_jitevent(CountStitches);
    for (const Program& program : Programs)
        for (int action = Nothing; action < ActionCount; action++)
            for (int atCall = 50; atCall < 300; atCall += atCall < 90 ? 1 : 37)
            {
                const Plan plan{ Action(action), atCall, 0 };
                const std::string want = Run(program, plan, false), got = Run(program, plan, true);
                runs++;
                if (got == want && got.find("error") == std::string::npos) continue;
                bad++;
                printf("  FAIL: %s, action %d at call %d: %s, interpreted %s\n", program.name, action, atCall, got.c_str(), want.c_str());
            }
    gmod_set_jitevent(nullptr);
    if (g_stitches < uint64_t(runs)) { bad++; printf("  FAIL: only %llu calls were stitched\n", static_cast<unsigned long long>(g_stitches)); }
    printf("stitched traces: %d of %d runs differ, %llu stitches\n", bad, runs, static_cast<unsigned long long>(g_stitches));
    return bad;
}
}
