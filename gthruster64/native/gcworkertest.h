// Stress test of the collector worker (gcworker.h): this thread plays the game thread. It calls
// Lua, offers the state, waits, takes it back, tens of thousands of times, and everything the
// program computes and every finalizer must be as in a run without the worker. Included by
// vmdiff.cpp and by gcassert.cpp (the same on a VM with LuaJIT's assertions), after gcstab.h.
#pragma once
#include "gcworker.h"

namespace gcworkertest
{
// Every kind of object: tables (small, large, weak), strings, closures, coroutines, userdata
// with and without __gc, resurrection; live data is checked while it changes.
static const char g_program[] =
    "math.randomseed(7) local R = math.random\n"
    "local live, sums, big, cos, ring = {}, {}, {}, {}, {}\n"
    "local weakk, weakv = setmetatable({}, {__mode = 'k'}), setmetatable({}, {__mode = 'v'})\n"
    "made, finalized, twice, bad, saved = 0, 0, 0, 0, {}\n"
    "local seen, plain = {}, newproxy(true)\n"
    "local function proxy()\n"
    "  made = made + 1 local id, p = made, newproxy(true) local held = {id = id}\n"
    "  getmetatable(p).__gc = function(o)\n"
    "    if seen[id] then twice = twice + 1 end seen[id] = true finalized = finalized + 1\n"
    "    if held.id ~= id or ready() ~= 0 then bad = bad + 1 end\n"
    "    if id % 50 == 0 then saved[#saved + 1] = o end\n"     // resurrected
    "  end return p\n"
    "end\n"
    "for i = 1, 20000 do big[i] = {i} end\n"
    "for i = 1, 3000 do live[i] = {i, 's' .. i, function() return i end} sums[i] = i end\n"
    "local h = 0\n"
    "function step(n)\n"
    "  if ready() ~= 0 then bad = bad + 1 end\n"
    "  for c = 1, 12 do\n"
    "    local i = R(1, 3000) local o = live[i]\n"
    "    if o[1] ~= sums[i] or o[2] ~= 's' .. sums[i] or o[3]() ~= sums[i] then bad = bad + 1 end\n"
    "    h = (h * 31 + o[1]) % 1000000007\n"
    "    local v = n * 100 + c live[i] = {v, 's' .. v, function() return v end} sums[i] = v\n"
    "    ring[c] = {v, {n}, 'junk' .. v}\n"
    "  end\n"
    "  local a, b = R(1, 20000), R(1, 20000) big[a], big[b] = big[b], big[a]\n"
    "  local x = big[a][1] big[a] = {x} h = (h + x) % 1000000007\n"
    "  if n % 3 == 0 then ring[R(13, 60)] = proxy() end\n"
    "  if n % 2 == 0 then ring[R(61, 99)] = newproxy(plain) end\n"
    "  local k = {} weakk[k] = n weakv[n % 500] = {n} ring[R(100, 140)] = k\n"
    "  if weakk[k] ~= n or weakv[n % 500] and weakv[n % 500][1] ~= n then bad = bad + 1 end\n"
    "  local s = n % 40 + 1\n"
    "  if not cos[s] or coroutine.status(cos[s]) == 'dead' then\n"
    "    cos[s] = coroutine.create(function(q) for t = 1, 5 do local u = {q, t} if ready() ~= 0 then bad = bad + 1 end coroutine.yield(u[1] + u[2]) end end)\n"
    "  end\n"
    "  local _, r = coroutine.resume(cos[s], n) h = (h * 7 + (r or 1)) % 1000000007\n"
    "  if n % 5000 == 0 then local t = {} for i = 1, 30000 do t[i] = {i} end ring[150] = t end\n"
    "  if n % 7000 == 0 then for i = 1, 20000 do if #big[i] ~= 1 then bad = bad + 1 end end end\n"
    "end\n"
    "function finish()\n"
    "  local s = 0 for i = 1, 20000 do s = s + big[i][1] end\n"
    "  live, sums, big, cos, ring = {}, {}, {}, {}, {}\n"
    "  for i = 1, 4 do collectgarbage() end\n"
    "  local w = 0 for _ in pairs(weakk) do w = w + 1 end for _ in pairs(weakv) do w = w + 1 end\n"
    "  return string.format('h %d sum %d made %d finalized %d saved %d twice %d bad %d weak %d', h, s, made, finalized, #saved, twice, bad, w)\n"
    "end\n";

static int Ready(lua_State* L) { lua_pushinteger(L, gmod_gcoff_ready(gmod_gcoff_getstate() ? gmod_gcoff_getstate() : L)); return 1; }

struct Result { std::string out; GmodGcState st; double stepMs; };

static Result Run(int calls, bool worker)
{
    using namespace gcworker;
    Result r{};
    gmod_set_gcpace(1, 1.0 / gcstab::Ms(1));
    lua_State* L = luaL_newstate();
    luaL_openlibs(L);
    lua_pushcfunction(L, Ready); lua_setglobal(L, "ready");
    if (worker) gmod_gcoff_state(L);
    auto call = [&](const char* fn, int n, int results)
    {
        lua_getglobal(L, fn); lua_pushinteger(L, n);
        if (lua_pcall(L, 1, results, 0)) { r.out = std::string("error: ") + lua_tostring(L, -1); return false; }
        return true;
    };
    if (luaL_dostring(L, g_program)) r.out = std::string("error: ") + lua_tostring(L, -1);
    uint32_t rnd = 1;
    for (int n = 1; n <= calls && r.out.empty(); n++)
    {
        if (n % 4 == 0) gmod_gcframe();
        if (!call("step", n, 0)) break;
        if (!worker) continue;
        // waits of 0 to 60 us; the deadline often passes first, and often the take-back comes
        // while the worker has not started or is in a step
        rnd = rnd * 1664525 + 1013904223;
        const double ms = (rnd >> 16) % 4 ? ((rnd >> 18) % 60) / 1000.0 : 0;
        if (!Offer(ms + (rnd >> 8 & 1) * 0.05)) continue;
        for (const uint64_t end = __rdtsc() + static_cast<uint64_t>(ms * g_ticksPerMs); __rdtsc() < end;) YieldProcessor();
        TakeBack();
    }
    gmod_gcstate(L, &r.st, 0);
    if (r.out.empty() && call("finish", 0, 1)) r.out = lua_tostring(L, -1);
    lua_close(L);
    if (gmod_gcoff_getstate()) r.out += " (lua_close left the state with the worker)";
    gmod_set_gcpace(0, 0);
    return r;
}

static int Test(int calls)
{
    using namespace gcworker;
    int bad = 0;
    auto expect = [&](bool ok, const std::string& what) { printf("  %s: %s\n", ok ? "ok" : "FAIL", what.c_str()); if (!ok) bad++; };
    printf("collector worker (lua-stability-plan step 3), %d calls:\n", calls);
    if (!Start({ gmod_gcoff_getstate, gmod_gcoff_ready, gmod_gcoff_step }, 1.0 / gcstab::Ms(1))) { printf("  FAIL: no worker\n"); return 1; }
    g_offers = g_missed = g_steps = g_workTicks = g_waitWorst = g_waitTotal = 0;
    Result one = Run(calls, false), two = Run(calls, true);
    Stop();
    char line[300];
    sprintf_s(line, "%llu hand-overs, %llu taken back before the worker began, %llu worker steps, %.0f%% of the collector's work, wait for the worker worst %.3f ms, average %.4f ms",
        g_offers, g_missed, g_steps, 100.0 * two.st.offwork / (two.st.work ? two.st.work : 1), g_waitWorst / g_ticksPerMs, g_waitTotal / g_ticksPerMs / (g_offers ? g_offers : 1));
    expect(g_offers > uint64_t(calls) / 4 && g_steps > uint64_t(calls) / 20 && one.st.offwork == 0, line);
    expect(one.out == two.out && one.out.find(" twice 0 bad 0 ") != std::string::npos, "alone:  " + one.out);
    expect(one.out == two.out, "worker: " + two.out);
    sprintf_s(line, "%u collections alone, %u with the worker", one.st.cycles, two.st.cycles);
    expect(one.st.cycles > 3 && two.st.cycles > 3, line);
    return bad;
}
}
