// How long one collector step takes on a heap of a large server's size (150 to 250 MB), by phase, and what the long
// ones were made of: the thread's own time, memory given back to Windows, or time Windows took away. Built by
// build-vmdiff.cmd; needs no stock lua_shared.dll.
#include <windows.h>
#include <psapi.h>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <intrin.h>
#include <vector>
#include "obj/luajit/src/lua.hpp"
#include "obj/luajit/src/lj_gmodapi.h"

namespace
{
double g_ticksPerMs;
double Ms(uint64_t ticks) { return double(ticks) / g_ticksPerMs; }

void Calibrate()
{
    LARGE_INTEGER frequency, start, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    const uint64_t ticks = __rdtsc();
    do QueryPerformanceCounter(&now); while (now.QuadPart - start.QuadPart < frequency.QuadPart / 10);
    g_ticksPerMs = double(__rdtsc() - ticks) * double(frequency.QuadPart) / double(now.QuadPart - start.QuadPart) / 1000.0;
}

// 700000 entity-like tables with strings, closures and userdata, and large tables: about 200 MB.
const char g_setup[] = R"(
local proto = newproxy(true)
live, groups, ring = {}, {}, {}
for g = 1, 20 do
  local group = {}
  for i = 1, 35000 do
    local n = g * 100000 + i
    if i % 100 == 0 then gap() end
    group[i] = { n, name = 'ent' .. n, pos = { n, n, n }, think = i % 4 == 0 and function() return n end or nil, ud = i % 8 == 0 and newproxy(proto) or nil }
  end
  groups[g] = group
end
for b = 1, 8 do local t = {} for i = 1, 100000 do t[i] = i end live[b] = t end
function churn(f)
  for i = 1, 400 do ring[i] = { i, f, 's' .. (i * 7 + f), { i } } end
end
function nothing() end
function dropgroups() for g = 1, 16 do groups[g] = nil end end
function dropnewest() for g = 3, 20 do groups[g] = nil end end
function makehuge()
  huge = {} for i = 1, 4000000 do huge[i] = i end
  hugehash = {} for i = 1, 1000000 do hugehash[i * 1000003] = i end
end
function drophuge() huge, hugehash = nil end
function makestrings() names = {} for i = 1, 600000 do names[i] = 'a name of some length ' .. i end end
function dropstrings() names = nil end
function makeweak()
  weak = setmetatable({}, { __mode = 'k' }) for i = 1, 200000 do weak[{}] = i end
end
function makeblocks() blocks = {} for i = 1, 300 do blocks[i] = string.rep('x', 300000 + i) end end
function dropblocks() blocks = nil end
function makeco()
  local function deep(n) if n == 0 then coroutine.yield() return 0 end return 1 + deep(n - 1) end
  co = coroutine.create(function() deep(15000) end) coroutine.resume(co)
end
)";

struct Phase { uint64_t longest, cpu, total; uint32_t steps; };
struct Scenario { const char* name; const char* prepare; const char* begin; const char* frame; bool fragmented; };
const Scenario g_scenarios[] =
{
    { "steady", "nothing", "nothing", "churn" },
    { "4/5 of the entities dropped", "nothing", "dropgroups", "churn" },
    { "the same between other allocations", "nothing", "dropgroups", "churn", true },
    { "the newest 9/10 of the entities dropped", "nothing", "dropnewest", "churn" },
    { "the same between other allocations", "nothing", "dropnewest", "churn", true },
    { "32 MB array and 48 MB hash dropped", "makehuge", "drophuge", "churn" },
    { "600000 strings dropped", "makestrings", "dropstrings", "churn" },
    { "300 blocks of 300 KB dropped", "makeblocks", "dropblocks", "churn" },
    { "weak table of 200000", "makeweak", "nothing", "churn" },
    { "coroutine 15000 calls deep", "makeco", "nothing", "churn" },
};

const char* const g_phaseNames[GMOD_GCT__MAX] = { "atomic", "remark", "roots", "gray again", "separate", "mark finalizers", "clear weak",
    "string resize", "step", "full", "propagate", "sweep strings", "sweep", "finalize" };
Phase g_phases[GMOD_GCT__MAX];
GmodGcSlow g_worst;           // of the steps, by the thread's own time
uint32_t g_long, g_longOwn;   // steps over 1 ms: by the clock, by the thread's own time
bool g_atomicInStep;

void OnPhase(lua_State*, int phase, uint64_t ticks)
{
    Phase& p = g_phases[phase];
    p.steps++;
    p.total += ticks;
    p.longest = (std::max)(p.longest, ticks);
    g_atomicInStep |= phase == GMOD_GCT_ATOMIC;
}

// Every step; the atomic phase cannot be split and is not counted here.
void OnStep(lua_State*, const GmodGcSlow* s)
{
    if (g_atomicInStep) { g_atomicInStep = false; return; }
    if (Ms(s->ticks) >= 1) g_long++;
    if (Ms(s->cpu) >= 1) g_longOwn++;
    if (s->cpu > g_worst.cpu) g_worst = *s;
}

// Another part of the process takes address space between two of Lua's segments, as in the game: they cannot merge.
std::vector<void*> g_gaps;
bool g_fragmented;
int Gap(lua_State*)
{
    if (g_fragmented) g_gaps.push_back(VirtualAlloc(nullptr, 65536, MEM_RESERVE, PAGE_NOACCESS));
    return 0;
}

bool Call(lua_State* L, const char* function, int argument)
{
    lua_getglobal(L, function);
    lua_pushinteger(L, argument);
    if (!lua_pcall(L, 1, 0, 0)) return true;
    printf("  FAIL: %s\n", lua_tostring(L, -1));
    lua_pop(L, 1);
    return false;
}

size_t PrivateMb()
{
    PROCESS_MEMORY_COUNTERS_EX memory{ sizeof memory };
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof memory);
    return memory.PrivateUsage >> 20;
}

double RunScenario(const Scenario& scenario, bool verbose)
{
    gmod_set_gcpace(1, g_ticksPerMs);
    lua_State* L = luaL_newstate();
    luaL_openlibs(L);
    lua_pushcfunction(L, Gap);
    lua_setglobal(L, "gap");
    g_fragmented = scenario.fragmented;
    if (luaL_dostring(L, g_setup)) { printf("  FAIL: %s\n", lua_tostring(L, -1)); return 1e9; }
    if (!Call(L, scenario.prepare, 0)) return 1e9;
    lua_gc(L, LUA_GCCOLLECT, 0);
    GmodGcState before{}, after{};
    gmod_gcstate(L, &before, 0);
    const size_t privateBefore = PrivateMb();
    for (Phase& p : g_phases) p = {};
    g_worst = {};
    g_long = g_longOwn = 0;
    g_atomicInStep = false;
    Call(L, scenario.begin, 0);
    gmod_set_gcslow(OnStep, 0);
    gmod_set_gctimer(OnPhase);
    int frame = 0;
    do
    {
        gmod_gcframe();
        if (!Call(L, scenario.frame, ++frame)) break;
        gmod_gcstate(L, &after, 0);
    } while (after.cycles < before.cycles + 2 && frame < 60000);
    gmod_set_gctimer(nullptr);
    gmod_set_gcslow(nullptr, 0);
    printf("%s: heap %.0f to %.0f MB, process %zu to %zu MB, %d frames\n", scenario.name, before.total / 1048576.0, after.total / 1048576.0, privateBefore, PrivateMb(), frame);
    printf("  longest step without the atomic phase: %.2f ms of its own time (%.2f by the clock); %.2f ms of it in %llu returns to Windows; %.0f KB freed; state %d to %d; over 1 ms: %u, own time %u\n",
        Ms(g_worst.cpu), Ms(g_worst.ticks), Ms(g_worst.sysfreeticks), g_worst.sysfrees, g_worst.freed / 1024.0, g_worst.from, g_worst.to, g_long, g_longOwn);
    if (verbose)
        for (int i = 0; i < GMOD_GCT__MAX; i++)
            if (g_phases[i].steps) printf("    %-16s longest %7.2f ms, total %8.1f ms, %u\n", g_phaseNames[i], Ms(g_phases[i].longest), Ms(g_phases[i].total), g_phases[i].steps);
    const double longest = Ms(g_worst.cpu);
    lua_close(L);
    for (void* gap : g_gaps) VirtualFree(gap, 0, MEM_RELEASE);
    g_gaps.clear();
    gmod_set_gcpace(0, 0);
    return longest;
}
}

// A step is meant to take 0.25 ms; one piece of work may go over that, but none of the pieces measured here takes 1 ms.
constexpr double OwnTimeLimitMs = 2.0;

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    Calibrate();
    const bool verbose = argc > 1 && !strcmp(argv[1], "-v");
    uint64_t cycles = 0;
    const uint64_t t0 = __rdtsc();
    for (int i = 0; i < 100000; i++) QueryThreadCycleTime(GetCurrentThread(), &cycles);
    printf("reading the thread's own time: %.0f ns\n", Ms(__rdtsc() - t0) * 10.0);
    double longest = 0;
    for (const Scenario& scenario : g_scenarios) longest = (std::max)(longest, RunScenario(scenario, verbose));
    const bool ok = longest < OwnTimeLimitMs;
    printf("%s: the longest step ran %.2f ms of its own time (limit %.1f)\n", ok ? "PASS" : "FAIL", longest, OwnTimeLimitMs);
    return ok ? 0 : 1;
}
