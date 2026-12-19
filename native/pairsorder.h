// The order of pairs() over string keys (lua_pairs_order, lj_gmod.h): the same in every process
// and the same as in GMod's stock VM. Included by vmdiff.cpp, after the stock lua_shared is
// loaded and before its exports are redirected.
#pragma once
#include <algorithm>

namespace pairsorder
{
// Tables filled, emptied and filled again with keys like those addons use; returns every key in
// the order pairs() gives it. With the collector stopped the result depends on the program
// alone: otherwise a removed key whose string was collected is a new string when it comes back,
// and takes another place, in the stock VM too.
static const char g_program[] =
    "local seed, stop = %d, %s if stop then collectgarbage('stop') end\n"
    "math.randomseed(seed) local R = math.random\n"
    "local out = {}\n"
    "local function dump(t) local o = {} for k in pairs(t) do o[#o + 1] = tostring(k) end out[#out + 1] = table.concat(o, ',') end\n"
    "local words = {'models/props_c17/oildrum', 'STEAM_0:1:', 'weapon_', 'npc_', 'Think', 'HUDPaint', 'x', 'y', 'id', 'sound/ambient/', '7656119'}\n"
    "local function key()\n"
    "  local r = R(1, 10)\n"
    "  if r <= 4 then return words[R(1, #words)] .. R(1, 400) end\n"
    "  if r == 5 then return words[R(1, #words)] end\n"
    "  if r == 6 then return string.char(R(97, 122)) end\n"
    "  if r == 7 then return string.rep(string.char(R(97, 122)), R(1, 60)) end\n"
    "  if r == 8 then return R(1, 300) end\n"
    "  if r == 9 then return R(1, 100) / 8 end\n"
    "  return words[R(1, #words)] .. R(1, 30) .. '/' .. string.rep('z', R(0, 40)) .. R(1, 99)\n"
    "end\n"
    "for c = 1, 60 do\n"
    "  local t = {}\n"
    "  if c %% 5 == 0 then t = {PrintName = 'a', Author = 'b', Contact = '', Purpose = '', Instructions = '', Spawnable = true, AdminOnly = false,"
    " Slot = 1, SlotPos = 2, Primary = {}, Secondary = {}, ['weapon_' .. c] = 1, [c] = 2, key(), key()} dump(t) end\n"
    "  if c %% 7 == 0 then t = {a = 1, b = 2, name = 3, func = 4, delay = 5, 1, 2, 3, [10] = 1, [true] = 4, [false] = 2} end\n"
    "  for i = 1, R(1, 400) do local k = key() if R(1, 3) == 1 then t[k] = nil else t[k] = i end if i %% 97 == 0 then dump(t) end end\n"
    "  dump(t) for k in pairs(t) do if R(1, 2) == 1 then t[k] = nil end end\n"
    "  dump(t) for i = 1, 50 do t[key()] = i end dump(t)\n"
    "end\n"
    "return table.concat(out, '\\n')";

template <class V> static std::string Order(const V& vm, int seed, bool stop)
{
    char p[sizeof g_program + 32];
    snprintf(p, sizeof p, g_program, seed, stop ? "true" : "false");
    lua_State* L = vm.newstate();
    vm.openlibs(L);
    std::string r = vm.loadbuffer(L, p, strlen(p), "=order") || vm.pcall(L, 0, 1, 0) ? "error: " : "";
    const char* s = vm.tolstring(L, -1, nullptr);
    r += s ? s : "(no string)";
    vm.close(L);
    return r;
}

// vmdiff --order: the exit code is a hash of what the new VM gives.
template <class V> static unsigned Hash(const V& fresh)
{
    unsigned h = 2166136261u;
    for (int seed = 1; seed <= 20; seed++)
        for (char c : Order(fresh, seed, true)) h = (h ^ static_cast<unsigned char>(c)) * 16777619u;
    return h & 0x3fffffff;
}

static unsigned Child()
{
    wchar_t self[MAX_PATH], cmd[MAX_PATH + 16];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    swprintf_s(cmd, L"\"%s\" --order", self);
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(self, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return ~0u;
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = ~0u;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return code;
}

// Keys that differ only where the stock hash does not look: ns per lookup, best of 3.
static double PathLookup(bool on)
{
    gmod_set_pairsorder(on);
    double best = 1e9;
    for (int rep = 0; rep < 3; rep++)
    {
        lua_State* L = luaL_newstate();
        luaL_openlibs(L);
        if (luaL_dostring(L, "local k, t = {}, {} for i = 1, 2000 do k[i] = string.format('models/props_c17/oildrum%04d.mdl', i) t[k[i]] = i end\n"
                             "collectgarbage() collectgarbage('stop') local s, c = 0, os.clock()\n"
                             "for r = 1, 2000 do for i = 1, 2000 do s = s + t[k[i]] end end return (os.clock() - c) / 4e6 * 1e9"))
        { printf("  %s\n", lua_tostring(L, -1)); lua_close(L); return 1e9; }
        best = (std::min)(best, double(lua_tonumber(L, -1)));
        lua_close(L);
    }
    gmod_set_pairsorder(1);
    return best;
}

template <class V> static int Test(const V& stock, const V& fresh)
{
    int bad = 0;
    auto expect = [&](bool ok, const std::string& what) { printf("  %s: %s\n", ok ? "ok" : "FAIL", what.c_str()); if (!ok) bad++; };
    printf("pairs() order:\n");
    const int runs = 100;
    int same = 0, gcSame = 0, offSame = 0;
    for (int seed = 1; seed <= runs; seed++)
    {
        std::string a = Order(stock, seed, true);
        same += a.size() > 1000 && a == Order(fresh, seed, true);
        gcSame += Order(stock, seed, false) == Order(fresh, seed, false);
        gmod_set_pairsorder(0);
        offSame += a == Order(fresh, seed, true);
        gmod_set_pairsorder(1);
    }
    expect(same == runs, std::to_string(same) + " of " + std::to_string(runs) + " random programs iterate in the stock VM's order (" + std::to_string(gcSame) +
                         " with the collector running, " + std::to_string(offSame) + " with lua_pairs_order=0)");
    unsigned a = Child(), b = Child(), here = Hash(fresh);
    expect(a == b && a == here && a != ~0u, "two fresh processes and this one iterate in the same order");
    double off = PathLookup(false), on = PathLookup(true);
    char line[160];
    snprintf(line, sizeof line, "2000 model paths the stock hash cannot tell apart: %.1f ns per lookup, %.1f with lua_pairs_order=0", on, off);
    expect(on < 60, line);
    printf("pairs() order: %s\n", bad ? "FAIL" : "PASS");
    return bad;
}
}
