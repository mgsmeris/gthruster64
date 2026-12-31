// Differential test of the new VM (LuaJIT 2.1 from third_party, statically linked) against
// GMod's stock lua_shared.dll: every case runs in both, and the results or error messages
// must be identical. Exit code 0 only when no case differs. The game's type checks (isstring and
// the like, from the game's own DLLs) run in both as well, with their calls made and with the
// calls recorded as their results (jit_type_checks).
//   vmdiff.exe            run all cases, print the differing ones
//   vmdiff.exe -v         print every case
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include "obj/luajit/src/lua.h"
#include "obj/luajit/src/lauxlib.h"
#include "obj/luajit/src/lualib.h"
}
#include "obj/luajit/src/lj_gmodapi.h"
#include "jitstat.h"

struct Vm
{
    const char* name;
    lua_State* (*newstate)();
    void (*openlibs)(lua_State*);
    int (*loadbuffer)(lua_State*, const char*, size_t, const char*);
    int (*pcall)(lua_State*, int, int, int);
    const char* (*tolstring)(lua_State*, int, size_t*);
    int (*gettop)(lua_State*);
    void (*settop)(lua_State*, int);
    int (*type)(lua_State*, int);
    void (*close)(lua_State*);
    void (*pushcclosure)(lua_State*, lua_CFunction, int);
    void (*setfield)(lua_State*, int, const char*);
    void* (*newuserdata)(lua_State*, size_t);
    void (*pushlightuserdata)(lua_State*, void*);
    uint32_t (*traces)(lua_State*);   // the traces a state holds, read from the VM's own JIT state
};

static uint32_t NewTraces(lua_State* L)
{
    GmodJitState s;
    gmod_jitstate(L, &s);
    return s.alive;
}

// The stock VM's JIT state by its offsets (jitstat.h); a stock lua_State keeps its global_State at +10h.
static uint32_t StockTraces(lua_State* L)
{
    return jitstat::Read(*reinterpret_cast<const unsigned char**>(reinterpret_cast<char*>(L) + 0x10)).alive;
}

static Vm NewVm()
{
    return { "new", luaL_newstate, luaL_openlibs, luaL_loadbuffer, lua_pcall, lua_tolstring, lua_gettop, lua_settop, lua_type, lua_close,
             lua_pushcclosure, lua_setfield, lua_newuserdata, lua_pushlightuserdata, NewTraces };
}

template <class T> static bool Get(HMODULE m, const char* n, T& out)
{
    out = reinterpret_cast<T>(GetProcAddress(m, n));
    if (!out) printf("stock lua_shared: %s missing\n", n);
    return out != nullptr;
}

static HMODULE g_stock;
#include "vmslots.h"
#include "gcport.h"
#include "gcstab.h"
#include "gcworkertest.h"
#include "luaapitest.h"
#include "pairsorder.h"
#include "stitchtest.h"
#include "manytargetstest.h"

static bool StockVm(Vm& vm)
{
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    HMODULE m = LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\lua_shared.dll");
    if (!m) { printf("stock lua_shared: load failed (%lu)\n", GetLastError()); return false; }
    g_stock = m;
    vm.name = "stock";
    vm.traces = StockTraces;
    return Get(m, "luaL_newstate", vm.newstate) & Get(m, "luaL_openlibs", vm.openlibs) & Get(m, "luaL_loadbuffer", vm.loadbuffer) &
           Get(m, "lua_pcall", vm.pcall) & Get(m, "lua_tolstring", vm.tolstring) & Get(m, "lua_gettop", vm.gettop) &
           Get(m, "lua_settop", vm.settop) & Get(m, "lua_type", vm.type) & Get(m, "lua_close", vm.close) &
           Get(m, "lua_pushcclosure", vm.pushcclosure) & Get(m, "lua_setfield", vm.setfield) & Get(m, "lua_newuserdata", vm.newuserdata) &
           Get(m, "lua_pushlightuserdata", vm.pushlightuserdata);
}

// "compile error: <msg>", "runtime error: <msg>" or the results joined by ", "
// (each through tostring, so types show as their usual text). traces: how many the state holds at the end.
static std::string Run(const Vm& vm, const char* chunk, uint32_t* traces = nullptr)
{
    lua_State* L = vm.newstate();
    vm.openlibs(L);
    std::string out;
    if (vm.loadbuffer(L, chunk, strlen(chunk), "=case") != 0)
        out = std::string("compile error: ") + vm.tolstring(L, -1, nullptr);
    else if (vm.pcall(L, 0, LUA_MULTRET, 0) != 0)
        out = std::string("runtime error: ") + (vm.tolstring(L, -1, nullptr) ? vm.tolstring(L, -1, nullptr) : "(non-string)");
    else
    {
        int n = vm.gettop(L);
        for (int i = 1; i <= n; i++)
        {
            if (i > 1) out += ", ";
            int t = vm.type(L, i);
            const char* s = (t == LUA_TSTRING || t == LUA_TNUMBER) ? vm.tolstring(L, i, nullptr) : nullptr;
            out += s ? s : t == LUA_TNIL ? "nil" : t == LUA_TBOOLEAN ? "(bool)" : "(other)";
        }
        if (!n) out = "(no results)";
    }
    if (traces) *traces = vm.traces(L);
    vm.close(L);
    return out;
}

// Syntax GMod adds to Lua, and the edges around it. Booleans are returned through
// tostring() so both VMs print them the same way.
static const char* const Cases[] = {
    // slots without a name of the script's: loop state, temporaries, varargs, C functions, another thread
    "local o = {} local a, b = 1, 'x' for i = 1, 2 do for k, v in pairs({5}) do for s = -3, 14 do local r = {debug.getlocal(1, s)} o[#o + 1] = s .. ':' .. select('#', debug.getlocal(1, s)) .. tostring(r[1]) end end end return table.concat(o, ' ')",
    "local function f(p, ...) local o = {} for s = -3, 10 do local n, v = debug.getlocal(1, s) o[#o + 1] = s .. ':' .. select('#', debug.getlocal(1, s)) .. tostring(n) .. (type(v) == 'table' and 'table' or tostring(n and v)) end return table.concat(o, ' ') end return f(1, 'v1', 'v2')",
    "local o = {} local t = setmetatable({}, {__index = function(_, k) for l = 1, 3 do for s = 1, 8 do o[#o + 1] = l .. '.' .. s .. tostring((debug.getlocal(l, s))) end end return 3 end}) local x = t.key + 1 return table.concat(o, ' ')",
    "local o = {} table.sort({2, 1}, function(a, b) if #o == 0 then for l = 1, 3 do for s = 1, 6 do o[#o + 1] = l .. '.' .. s .. tostring((debug.getlocal(l, s))) end end end return a < b end) return table.concat(o, ' ')",
    "local c = coroutine.create(function(a) local b = 2 for i = 1, 3 do coroutine.yield() end end) coroutine.resume(c, 1) local o = {} for l = 0, 1 do for s = -2, 8 do local n, v = debug.getlocal(c, l, s) o[#o + 1] = l .. '.' .. s .. ':' .. select('#', debug.getlocal(c, l, s)) .. tostring(n) .. tostring(n and v) end end return table.concat(o, ' ')",
    "local o = {} for i = 1, 1 do local z = 0 for s = -2, 12 do o[#o + 1] = s .. ':' .. select('#', debug.setlocal(1, 50 + s, 1)) end end return table.concat(o, ' ')",
    "local c = coroutine.create(function(a, ...) local b = 2 for i = 1, 3 do coroutine.yield() end end) coroutine.resume(c, 1, 7) local o = {} for s = -2, 8 do o[#o + 1] = s .. ':' .. tostring(debug.setlocal(c, 1, s, 1)) end return table.concat(o, ' ')",
    "local o = {} local function f(a, b) local c end for s = -1, 5 do o[#o + 1] = select('#', debug.getlocal(f, s)) .. tostring(debug.getlocal(f, s)) end return table.concat(o, ' ')",
    // what each library contains (names and types), so nothing GMod added or removed is missed
    "local k = {} for n, v in pairs(_G) do if type(n) == 'string' then k[#k + 1] = n .. ':' .. type(v) end end table.sort(k) return #k, table.concat(k, ' ')",
    "local k = {} for n, v in pairs(string) do if type(n) == 'string' then k[#k + 1] = n .. ':' .. type(v) end end table.sort(k) return #k, table.concat(k, ' ')",
    "local k = {} for n, v in pairs(table) do if type(n) == 'string' then k[#k + 1] = n .. ':' .. type(v) end end table.sort(k) return #k, table.concat(k, ' ')",
    "local k = {} for n, v in pairs(math) do if type(n) == 'string' then k[#k + 1] = n .. ':' .. type(v) end end table.sort(k) return #k, table.concat(k, ' ')",
    "local k = {} for n, v in pairs(os) do if type(n) == 'string' then k[#k + 1] = n .. ':' .. type(v) end end table.sort(k) return #k, table.concat(k, ' ')",
    "local k = {} for n, v in pairs(debug) do if type(n) == 'string' then k[#k + 1] = n .. ':' .. type(v) end end table.sort(k) return #k, table.concat(k, ' ')",
    "local k = {} for n, v in pairs(coroutine) do if type(n) == 'string' then k[#k + 1] = n .. ':' .. type(v) end end table.sort(k) return #k, table.concat(k, ' ')",
    "local k = {} for n, v in pairs(bit) do if type(n) == 'string' then k[#k + 1] = n .. ':' .. type(v) end end table.sort(k) return #k, table.concat(k, ' ')",
    "local k = {} for n, v in pairs(package) do if type(n) == 'string' then k[#k + 1] = n .. ':' .. type(v) end end table.sort(k) return #k, table.concat(k, ' ')",
    "return type(io)",
    // return values of the standard libraries (GMod's table.insert returns the new index)
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(table.insert({}, 'a'))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "local t = {1, 2, 3} return r(table.insert(t, 'x')), r(table.insert(t, 2, 'y')), r(t[2], t[3], #t)",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "local t = {1, 2, 3} return r(table.insert(t, 1, 'z')), r(table.insert(t, #t + 1, 'w')), r(#t)",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "local t = {} local s = 0 for i = 1, 3000 do s = s + table.insert(t, i * 2) end return r(s, #t)",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "local t = {} local s = 0 for i = 1, 3000 do s = s + table.insert(t, 1, i) end return r(s, #t, t[1])",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "local t = {} for i = 1, 200 do local k = table.insert(t, i) t[k] = k * 3 end return r(t[1], t[200], #t)",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(pcall(table.insert, {}, 1, 2, 3))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "local t = {5, 3, 1} return r(table.remove(t)), r(table.remove(t, 1)), r(table.remove({})), r(table.sort(t)), r(table.concat({1, 2}, ','))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(table.getn({1, 2})), r(table.maxn({1, 2, nil, 4})), r(table.foreach({a = 1}, function(k, v) return v end)), r(table.foreachi({7}, function(i, v) end)), r(pcall(table.setn, {}, 1))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(assert(1, 2, 3)), r(rawequal(1, 1)), r(rawget({1}, 1)), r(rawset({}, 1, 2)), r(select(2, 'a', 'b', 'c')), r(select('#'))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(tonumber('0x10')), r(tonumber('z', 36)), r(tonumber('')), r(tostring(nil)), r(type(nil)), r(unpack({1, 2, 3})), r(unpack({1, 2, 3}, 2))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(next({})), r(ipairs({})), r(pairs({})), r(pcall(error)), r(xpcall(function() return 1, 2 end, print))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(setmetatable({}, nil)), r(getmetatable('')), r(getfenv(1) == _G), r(setfenv(1, _G) == _G), r(collectgarbage('step', 0)), r(type(collectgarbage('count')))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(gcinfo() >= 0), r(pcall(collectgarbage, 'bogus')), r(newproxy == nil)",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(('abc'):byte(1, -1)), r(string.char(65, 66)), r(('hello'):find('l')), r(('hello'):find('l', 1, true)), r(('hello'):find('x'))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(('a1b2'):gsub('%d', '#')), r(('key=val'):match('(%w+)=(%w+)')), r(('abc'):rep(2, ',')), r(('abc'):sub(2)), r(('Ab'):lower(), ('Ab'):upper(), ('ab'):reverse(), ('ab'):len())",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "local o = {} for a, b in ('a=1, b=2'):gmatch('(%w+)=(%w+)') do o[#o + 1] = a .. b end return r(unpack(o))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(string.format('%d %s %5.2f %x %q %%', 3, 'x', 1.5, 255, 'q')), r(pcall(string.format, '%d', 'x'))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(math.floor(-1.5), math.ceil(-1.5), math.abs(-2), math.max(1, 5, 3), math.min(4, 2), math.fmod(7, 3), math.modf(3.7), math.frexp(8), math.ldexp(1, 3))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(math.huge, -math.huge, math.pi, math.sqrt(16), math.pow(2, 10), math.log(1), math.log10(100), math.exp(0), math.random(1, 1), math.randomseed(1))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "local co = coroutine.create(function(a) local b = coroutine.yield(a + 1) return b * 2 end) return r(coroutine.resume(co, 1)), r(coroutine.resume(co, 5)), r(coroutine.resume(co)), r(coroutine.status(co)), r(coroutine.running())",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "local f = coroutine.wrap(function() coroutine.yield(1, 2) return 3 end) return r(f()), r(f()), r(pcall(f))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(bit.band(12, 10), bit.bor(12, 10), bit.bxor(12, 10), bit.bnot(0), bit.lshift(1, 4), bit.rshift(256, 4), bit.arshift(-256, 4), bit.tobit(2^32 + 1), bit.tohex(255), bit.rol(1, 1), bit.ror(1, 1), bit.bswap(1))",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "return r(type(os.clock()), type(os.time()), os.date('%Y', 0), os.difftime(5, 2), os.time({year = 2000, month = 1, day = 1, hour = 12}) > 0)",
    "local function r(...) local o = {select('#', ...)} for i = 1, select('#', ...) do local v = select(i, ...) local t = type(v) o[#o + 1] = (t == 'table' or t == 'function' or t == 'userdata' or t == 'thread') and t or tostring(v) end return table.concat(o, ' ') end " "local i = debug.getinfo(1, 'Sl') return r(i.short_src, i.currentline, i.what, debug.getinfo(print).what, type(debug.traceback()), debug.getlocal(1, 1))",
    // C-style operators
    "return tostring(1 != 2), tostring(1 != 1)",
    "return tostring(!true), tostring(!nil), tostring(!0)",
    "return tostring(true && false), tostring(true && 1)",
    "return tostring(false || 1), tostring(nil || false)",
    "return tostring(!1 == 2), tostring(not 1 == 2)",
    "return tostring(1 || 2 && false), tostring(1 or 2 and false)",
    "return tostring(1 ~= 2), tostring(not nil)",
    "return tostring(!(1 == 1))",
    "local a = 5 return tostring(a != 5 && a != 6)",
    // comments
    "// a comment\nreturn 1",
    "/* block */ return 2",
    "return 1 /* inline */ + 2",
    "/*\nline 2\nline 3\n*/ error('after block')",
    "return 10 // 3",
    "return '/* not a comment */', \"// nor this\"",
    "return 1--[[x]]+2",
    "/* unterminated",
    "return 1 /* a */ /* b */ + /**/ 3",
    "/* nested /* not */ return 7",
    "return 4 /",
    // continue
    "local s = 0 for i = 1, 5 do if i == 3 then continue end s = s + i end return s",
    "local s, i = 0, 0 while i < 5 do i = i + 1 if i % 2 == 0 then continue end s = s + i end return s",
    "local i, n = 0, 0 repeat i = i + 1 if i < 3 then continue end n = n + 1 until i >= 5 return i, n",
    "local s = 0 for k, v in pairs({1, 2, 3}) do if v == 2 then continue end s = s + v end return s",
    "local s = 0 for i = 1, 3 do for j = 1, 3 do if j == 2 then continue end s = s + j end end return s",
    "continue",
    "local continue = 1 return continue",
    "local t = {continue = 1} return t.continue",
    "for i = 1, 2 do local x = i continue end return 1",
    "for i = 1, 3 do if i == 1 then continue end do return i end end",
    "local f = {} for i = 1, 3 do if i == 2 then continue end f[#f+1] = function() return i end end return f[1](), f[2]()",
    // standard syntax both must agree on
    "goto skip error('no') ::skip:: return 'goto ok'",
    "return 0x10, 1e2, 5 % 3, 2 ^ 10, #'abc'",
    "return 'a' .. 'b', \"\\65\\066\"",
    "return 1 +",
    "local x = = 1",
    "return \"unfinished",
    "return [[long\nstring]]",
    "x = 1 return x",
    "return select('#', 1, nil, 3)",
    "return 0x7fffffff + 1",
    "return 1/0, -1/0",
    "return math.floor(3.7), math.max(1, 5, 3)",
    "return string.format('%5.2f', 3.14159)",
    "return ('x'):rep(3)",
    "return tostring(nil), tostring(true)",
    "error('plain')",
    "error({})",
    "local t = setmetatable({}, {__index = function(t, k) return k .. '!' end}) return t.hi",
    "return type(jit), type(bit), type(ffi), type(io), type(os)",
    "return _VERSION",
    // every global and every library key, sorted, so missing or extra functions show
    "local o = {} for k, v in pairs(_G) do o[#o+1] = k .. ':' .. type(v) end table.sort(o) return table.concat(o, ' ')",
    "local o = {} for _, l in ipairs({'string','table','math','os','debug','coroutine','package','jit','bit'}) do"
    " local t = _G[l] if type(t) == 'table' then local ks = {} for k in pairs(t) do ks[#ks+1] = tostring(k) end"
    " table.sort(ks) o[#o+1] = l .. '{' .. table.concat(ks, ',') .. '}' end end return table.concat(o, ' ')",
    "local o = {} for k in pairs(jit.opt or {}) do o[#o+1] = k end table.sort(o) return jit.arch, table.concat(o, ',')",
    "return package.path, package.cpath",
    "local r = debug.getregistry() return type(r), r == debug.getregistry(), next(r), getmetatable(r)",
    "local r = debug.getregistry() return tostring(r == debug.getregistry()), tostring(rawget(r, '_LOADED') ~= nil), tostring(getmetatable(r) ~= nil), tostring(debug.getmetatable(r) ~= nil), tostring(pcall(rawset, r, 'x', 1)), tostring(r.x)",
    "local o = {} for k, v in pairs(debug.getregistry()) do o[#o+1] = tostring(k) .. ':' .. type(v) end table.sort(o) return table.concat(o, ' ')",
    "local f = string.format return f('%.1f %.1f %.1f %.1f', 0.25, 0.35, 2.25, -2.25), f('%.0f %.0f %.0f', 0.5, 1.5, 2.5), f('%.2f %.3f', 1.005, 2.0005)",
    "local f = string.format return f('%.1e %.0e %g %.3g %.2g', 2.25, 2.5, 0.0001255, 1.2345e10, 0.125)",
    "local f = string.format return f('%5.2f|%-8.3f|%+.1f|%08.2f', 3.14159, 2.71828, 1.25, -1.5)",
    "return tostring(0.1 + 0.2), tostring(1e100), tostring(123456789012345678), tostring(2^63), tostring(-0.0), 1e15 + 0.5",
    "return string.format('%d %5d %x %X %o %c %s %q', 42, -7, 255, 255, 8, 65, 1.5, 1/3)",
    "local o = {} for k in pairs(package.loaded) do o[#o+1] = k end table.sort(o) return table.concat(o, ','), #package.loaders",
    "local o = {} for k in pairs(package.preload) do o[#o+1] = k end table.sort(o) return table.concat(o, ',')",
    "local o = {} for k in pairs(jit.util or {}) do o[#o+1] = k end table.sort(o) return table.concat(o, ',')",
    "return string.gfind == string.gmatch, math.mod == math.fmod, tostring(string.gfind ~= nil)",
    "return os.date('!%Y', 0), os.time({year = 2000, month = 1, day = 1, hour = 12})",
    "math.randomseed(42) return math.random(1, 1000000), math.random()",
    "return tostring(1e15), tostring(0.1), tostring(-0), tostring(2^53), 1e300 * 1e10",
    "return string.format('%q', 'a\\nb\\0c'), ('%5s|%-5s|'):format('a', 'b')",
    "local t = {} for i = 1, 10 do t[i] = i end table.remove(t, 1) table.insert(t, 1, 0) return table.concat(t, ',')",
    "local t = {5, 2, 8, 1} table.sort(t, function(a, b) return a > b end) return table.concat(t, ',')",
    "return tostring(coroutine.wrap(function() coroutine.yield(1) end)())",
    "return pcall(error, 'x', 0)",
    "return select(2, pcall(function() local a = nil; return a.b end))",
    "return select(2, pcall(function() return 1 + {} end))",
    "return select(2, pcall(function() return #nil end))",
    "return select(2, pcall(function() undefinedfn() end))",
    "return select(2, xpcall(function() error('deep') end, debug.traceback))",
    "return string.rep('ab', 3, ','), ('x'):byte(), #string.dump(function() end) > 0",
    "return tostring(next({})), rawlen and 'rawlen' or 'none', type(table.pack), type(table.unpack)",
    "local a <const> = 1 return a",
    "local f = |x| x + 1 return f(1)",
    "return 0b101",
    "return 1LL",
    "return \"\\u{48}\\z   i\"",
    "return 1 & 3",
    "return 7 // 2",
    // addresses a script can read carry GMod's mask: "0x" and 16 digits, and a value that is no object gives the mask itself
    "return #tostring({}), #tostring(function() end), #tostring(coroutine.create(print)), string.format('%p %p %p', 1, nil, true)",
    "local m = '8088082280880822' local function bits(h) if #h ~= 16 then return 'length ' .. #h end"
    " for i = 1, 16 do local k = tonumber(m:sub(i, i), 16) if bit.band(tonumber(h:sub(i, i), 16), k) ~= k then return 'digit ' .. i end end return 'masked' end"
    " local function p(v) return bits(string.format('%p', v):sub(3)) end local function s(v) return bits(tostring(v):match('0x(%x+)$')) end"
    " return p({}), p(print), p(function() end), p(coroutine.create(print)), p('s'), s({}), s(function() end), s(coroutine.create(print))",
    // a C function without a name in a traceback: where its closure keeps the function, masked (the same 4 GB as the closure, not the code)
    "local tb pcall(pcall, function() tb = debug.traceback() end) local at = tb:match(' at 0x(%x+)') local fn = string.format('%p', pcall):sub(3)"
    " return (tb:gsub('0x%x+', 'ADDRESS')), #at, tostring(at:sub(1, 8) == fn:sub(1, 8))",
    // the numbers of the built-in functions, and a traceback through one
    "return tostring(print), tostring(os.time), tostring(debug.getinfo), tostring(jit.attach), tostring(jit.opt.start), jit.util.funcinfo(string.format).ffid",
    "local tb table.sort({2, 1}, function(a, b) tb = tb or debug.traceback() return a < b end) return tb",
    // jit.attach only raises; of jit.util all but funcinfo and funcbc check nothing and give nothing, or zeros
    "return pcall(jit.attach, print, 'bc')",
    "return pcall(jit.attach)",
    "return pcall(function() jit.attach(print, 'bc') end)",
    "local u = jit.util local function c(...) return select('#', ...) end return c(u.funck(print, 1)), c(u.funck()), c(u.funcuvname(print, 0)), c(u.funcuvname()),"
    " c(u.traceinfo(1)), c(u.traceinfo()), c(u.traceir(1, 1)), c(u.traceir()), c(u.tracek(1, 1)), c(u.tracek()), c(u.tracesnap(1, 0)), c(u.tracesnap())",
    "local u = jit.util local function c(...) return select('#', ...) .. ':' .. table.concat({...}, ' ') end"
    " return c(u.tracemc(1)), c(u.tracemc()), c(u.traceexitstub(0)), c(u.traceexitstub()), c(u.ircalladdr(0)), c(u.ircalladdr())",
    "local s = 0 for i = 1, 1000 do s = s + i end return s, select('#', jit.util.traceinfo(1)), type(jit.util.funcbc(function() end, 0))",
    "local function keys(t) local k = {} for n, v in pairs(t) do k[#k + 1] = n .. ':' .. type(v) end table.sort(k) return table.concat(k, ' ') end"
    " return jit.util.funcinfo(print).addr, keys(jit.util.funcinfo(print)), jit.util.funcinfo(pairs).addr, keys(jit.util.funcinfo(function() end))",
    // upvalues of a function that is not Lua: nothing is given and nothing is set, after the arguments were checked in GMod's order
    "local function c(...) return select('#', ...) end return c(debug.getupvalue(pairs, 1)), c(debug.getupvalue(type, 1)), c(debug.getupvalue(ipairs, 1)),"
    " c(debug.getupvalue(coroutine.wrap(print), 1)), c(debug.upvalueid(print)), c(debug.upvalueid(print, 1))",
    "local n = select('#', debug.setupvalue(pairs, 1, print)) local s = 0 for k, v in pairs({1, 2, 3}) do s = s + v end return n, s",
    "return pcall(debug.getupvalue, pairs)",
    "return pcall(debug.getupvalue, 1, 1)",
    "return pcall(debug.setupvalue, pairs, 1)",
    "return pcall(debug.upvalueid, 1)",
    "return pcall(debug.upvalueid, function() end)",
    "local a, b = 1, 2 local function f() return a + b end return debug.getupvalue(f, 1), debug.setupvalue(f, 1, 5), f(), select('#', debug.getupvalue(f, 3)),"
    " type(debug.upvalueid(f, 1)), debug.upvalueid(f, 1) == debug.upvalueid(f, 1)",
    // what the VM says of itself
    "return jit.version, jit.version_num",
    "return jit.os, jit.arch",
    "return jit.status()",
    "return pcall(jit.opt.start, 'fma')",
    "jit.opt.start(1) local a = {jit.status()} jit.opt.start('-fold', 'hotloop=10') local b = {jit.status()} return #a, #b, table.concat(a, ' ', 2), table.concat(b, ' ', 2)",
};

// Differences that are intended: the case prefix, and why it may differ.
static const struct { const char* prefix; const char* why; } Known[] = {
    { "return jit.version, jit.version_num", "jit.version and jit.version_num name the real VM (LuaJIT 2.1 rolling)" },
    // syntax LuaJIT 2.1 accepts on top of GMod's: code that compiles in GMod means the
    // same; only code GMod rejects compiles here
    { "local continue = 1", "continue is a keyword only where a statement starts" },
    { "local t = {continue = 1}", "continue is a keyword only where a statement starts" },
    { "return 1 & 3", "bitwise operators" },
    { "local f = |x|", "short function syntax (different error text)" },
};

static const char* KnownWhy(const char* c)
{
    for (auto& k : Known) if (!strncmp(c, k.prefix, strlen(k.prefix))) return k.why;
    return nullptr;
}

// JIT reach: GMod library code that the stock VM leaves interpreted (the JIT monitor's
// worst positions in game). Each chunk runs hot in both VMs and must fail in neither; the
// traces each state then holds show whether the new one compiles more.
static const char* const JitCases[] = {
    // table.Merge (lua/includes/extensions/table.lua:85), source as shipped
    "local function Merge(dest, source, forceOverride) for k, v in pairs(source) do"
    " if (!forceOverride and istable(v) and istable(dest[k])) then Merge(dest[k], v) else dest[k] = v end end return dest end"
    " function istable(x) return type(x) == 'table' end"
    " local src = {a = 1, b = 2, c = {d = 3}, e = 'x'} local n = 0"
    " for i = 1, 20000 do local d = Merge({c = {}}, src) n = n + d.a end",
    // table.Copy (table.lua:28), without the debug.getmetatable call
    "local function Copy(t, lookup) if (t == nil) then return nil end local copy = {}"
    " for i, v in pairs(t) do if (type(v) != 'table') then copy[i] = v else lookup = lookup or {} lookup[t] = copy"
    " if (lookup[v]) then copy[i] = lookup[v] else copy[i] = Copy(v, lookup) end end end return copy end"
    " local src = {1, 2, 3, x = 'y', sub = {4, 5}} local n = 0"
    " for i = 1, 20000 do n = n + #Copy(src) end",
    // a Think-style hook loop over a keyed table, as notification.lua:151
    "local Notices = {} for i = 1, 8 do Notices['n' .. i] = {h = i} end local h = 0"
    " for f = 1, 20000 do for key, pnl in pairs(Notices) do if (pnl.h > 3) then continue end h = h + pnl.h end end",
};

static std::string RunJit(const Vm& vm, const char* body, uint32_t& traces)
{
    std::string chunk = std::string("for rep = 1, 10 do ") + body + " end";
    return Run(vm, chunk.c_str(), &traces);
}

// ---- the game's type checks (jit_type_checks: luavm.h, lj_ffrecord.c) ------------------------
// isstring, isnumber, istable, isfunction and isbool of the game's own DLLs run here. The DLLs are
// mapped without their imports, which these functions do not use: all they call is the Lua
// interface of the state, and that is the Iface below. In the stock VM its methods are
// lua_shared's own, and that run is the reference. The new VM must give the same with every call
// made and with the calls recorded as their results.
namespace typechecks
{
struct Iface { void* vtable; lua_State* state; };   // what a type check touches of a CLuaInterface

// The three methods on the new VM linked in here. lua_shared's own call its exports, which run the
// stock VM until the swap.
static void SetState(Iface* self, lua_State* L) { self->state = L; }
static bool IsType(Iface* self, int index, int type) { return lua_type(self->state, index) == type; }
static void PushBool(Iface* self, bool value) { lua_pushboolean(self->state, value); }
static void* g_methods[128];   // a vtable with these three at their slots (Methods)

static void* Methods()
{
    g_methods[31] = reinterpret_cast<void*>(&PushBool);
    g_methods[39] = reinterpret_cast<void*>(&IsType);
    g_methods[50] = reinterpret_cast<void*>(&SetState);
    return g_methods;
}

static Iface g_own, g_other;              // the interface of the state, and another one the DLL can point at
static void** g_dllIface;                 // where the mapped DLL keeps its interface pointer
static const luavm::TypeCheckDll* g_dll;  // the DLL whose functions the script runs, and where it is mapped
static HMODULE g_mapped;
static lua_State* g_main;
static std::string g_threads;             // per where(): 'm' when the interface is on the main thread, else 'c'
static const Vm* g_vm;                    // the VM the script runs in

// The script's helpers. Flip and Where use no Lua API, so both VMs can call them.
static int Flip(lua_State*) { *g_dllIface = *g_dllIface == &g_own ? &g_other : &g_own; return 0; }
static int Where(lua_State*) { g_threads += g_own.state == g_main ? 'm' : 'c'; return 0; }

// compile(text): the text as a function, through the API of the script's VM. GMod's base library has no
// loadstring. Text that does not compile gives its message, and calling that ends the script.
static int Compile(lua_State* L)
{
    size_t size = 0;
    const char* text = g_vm->tolstring(L, 1, &size);
    if (!text) return 0;
    g_vm->loadbuffer(L, text, size, "=loop");
    return 1;
}

// GmodTypeCheckFn for the run without the swap: the functions of the mapped DLL, by address alone.
static int Mapped(lua_State* L, lua_CFunction f, GmodTypeCheck* tc)
{
    for (const luavm::TypeCheckSite& s : g_dll->sites)
    {
        if (reinterpret_cast<uint8_t*>(f) != luavm::At(g_mapped, static_cast<uint32_t>(s.code.rva))) continue;
        tc->type = s.type;
        tc->iface = g_dllIface;
        tc->base = *reinterpret_cast<void**>(reinterpret_cast<char*>(L) + luavm::StateIface);
        tc->state = &static_cast<Iface*>(tc->base)->state;
        return 1;
    }
    return 0;
}

static int g_recorded[LUA_TTHREAD + 1];   // calls recorded as their result, by the type tested for
static void CountRecorded(const GmodJitEvent* e) { if (e->kind == GMOD_JE_TYPECHECK) g_recorded[e->reason]++; }

// Every function with every kind of argument, in a loop of its own that gets compiled: without a hook, with a
// call hook set afterwards (it must see every call), and without again. Then the DLL pointing at another
// interface, whose thread holds no string: the function pushes there, so the call gives back its argument, and
// with a number that is true where the recorded result is false. Then two threads taking turns, and where the
// interface is left. Their loop leaves the call out of its first pass, which is always the interpreter's: so
// the first call a thread makes after the other one had the interface is one of the compiled loop.
static const char* const Script =
    "local names = { 'isstring', 'isnumber', 'istable', 'isfunction', 'isbool' }\n"
    "local N = 200\n"
    "local one = 'local f, v, n = ... local c = 0 for i = 1, n do if f(v) then c = c + 1 end end return c'\n"
    "local none = 'local f, v, n = ... local c = 0 for i = 1, n do if f() then c = c + 1 end end return c'\n"
    "local vals = { false, true, 1, 1.5, 'x', {}, function() end, print, coroutine.create(print), UD, LUD }\n"
    "local out = {}\n"
    "local function try(f, run, v)\n"
    "  local seen = 0\n"
    "  local a = run(f, v, N)\n"
    "  debug.sethook(function() if debug.getinfo(2, 'f').func == f then seen = seen + 1 end end, 'c')\n"
    "  local b = run(f, v, N)\n"
    "  debug.sethook()\n"
    "  local c = run(f, v, N)\n"
    "  if b ~= a or c ~= a or seen ~= N then return '(' .. a .. ' ' .. b .. ' ' .. c .. ' ' .. seen .. ')' end\n"
    "  return a == N and 'T' or a == 0 and 'F' or '(' .. a .. ')'\n"
    "end\n"
    "for _, name in ipairs(names) do\n"
    "  local f = _G[name]\n"
    "  local row = try(f, compile(none)) .. try(f, compile(one), nil)\n"
    "  for i = 1, #vals do row = row .. try(f, compile(one), vals[i]) end\n"
    "  out[#out + 1] = name .. ' ' .. row\n"
    "end\n"
    "where()\n"
    "local run = compile(one)\n"
    "local a = run(isstring, 'x', N)\n"
    "flip()\n"
    "local b = run(isstring, 'x', 120) + run(isstring, 1, 120)\n"
    "flip()\n"
    "out[#out + 1] = 'other ' .. a .. ' ' .. b .. ' ' .. run(isstring, 'x', N) + run(isstring, 1, N)\n"
    "local function loop(f, v, n) local c = 0 for i = 1, n do if i > 1 and f(v) then c = c + 1 end end return c end\n"
    "local turn = coroutine.wrap(function(f, v, n) while true do f, v, n = coroutine.yield(loop(f, v, n)) end end)\n"
    "local t = 0\n"
    "for r = 1, 30 do t = t + loop(isstring, 'x', 100) + turn(isstring, 'y', 100) + loop(isnumber, 'x', 100) + turn(isnumber, 2, 100) end\n"
    "isstring(1)\n"
    "where()\n"
    "t = t + turn(isstring, 'y', 100)\n"
    "where()\n"
    "out[#out + 1] = 'threads ' .. t\n"
    "isstring(1)\n"
    "where()\n"
    "return table.concat(out, ', ')\n";
// The arguments in order: none, nil, false, true, 1, 1.5, a string, a table, a Lua function, a C function, a thread,
// a userdata, a light userdata. The interface is on the main thread after the first part and after a call there
// that follows the turns, on the other thread after one more turn, and on the main thread again after a call there.
static const char* const Expected =
    "isstring FFFFFFTFFFFFF, isnumber FFFFTTFFFFFFF, istable FFFFFFFTFFFFF, isfunction FFFFFFFFTTFFF, isbool FFTTFFFFFFFFF, "
    "other 200 240 200, threads 9009, interface mmcm";

static HMODULE Map(const wchar_t* name)
{
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(g_stock, path, MAX_PATH);
    std::wstring file(path);
    file.replace(file.rfind(L'\\') + 1, std::wstring::npos, name);
    return LoadLibraryExW(file.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
}

// The script in a state of vm, with the five functions of the mapped DLL as globals and an interface that has the
// methods of vtable.
static std::string RunScript(const Vm& vm, HMODULE dll, const luavm::TypeCheckDll& d, void* vtable)
{
    static const char* const names[] = { "isstring", "isnumber", "istable", "isfunction", "isbool" };   // the order of TypeCheckDll::sites
    lua_State* L = vm.newstate();
    lua_State* elsewhere = vm.newstate();
    vm.openlibs(L);
    g_own = { vtable, L };
    g_other = { vtable, elsewhere };
    g_main = L;
    g_vm = &vm;
    g_threads.clear();
    g_dll = &d;
    g_mapped = dll;
    g_dllIface = reinterpret_cast<void**>(luavm::At(dll, d.iface));
    *g_dllIface = &g_own;
    *reinterpret_cast<void**>(reinterpret_cast<char*>(L) + luavm::StateIface) = &g_own;
    for (int i = 0; i < 5; i++)
    {
        vm.pushcclosure(L, reinterpret_cast<lua_CFunction>(luavm::At(dll, static_cast<uint32_t>(d.sites[i].code.rva))), 0);
        vm.setfield(L, LUA_GLOBALSINDEX, names[i]);
    }
    vm.pushcclosure(L, Flip, 0);
    vm.setfield(L, LUA_GLOBALSINDEX, "flip");
    vm.pushcclosure(L, Where, 0);
    vm.setfield(L, LUA_GLOBALSINDEX, "where");
    vm.pushcclosure(L, Compile, 0);
    vm.setfield(L, LUA_GLOBALSINDEX, "compile");
    vm.newuserdata(L, 8);
    vm.setfield(L, LUA_GLOBALSINDEX, "UD");
    vm.pushlightuserdata(L, &g_own);
    vm.setfield(L, LUA_GLOBALSINDEX, "LUD");
    std::string out;
    if (vm.loadbuffer(L, Script, strlen(Script), "=typechecks") != 0 || vm.pcall(L, 0, 1, 0) != 0) out = "error: ";
    const char* text = vm.tolstring(L, -1, nullptr);
    out += text ? text : "(no text)";
    out += ", interface " + g_threads;
    vm.close(L);
    vm.close(elsewhere);
    return out;
}

static bool KnownBuild(HMODULE dll, const luavm::TypeCheckDll& d)
{
    for (const luavm::TypeCheckSite& s : d.sites)
        if (!enginepatch::MatchesBuild(reinterpret_cast<const unsigned char*>(dll), s.code)) return false;
    return true;
}

// The script with the VM asking `known` which functions are type checks; false unless a call to each of the five
// was recorded as its result.
static std::string RunRecorded(const Vm& vm, HMODULE dll, const luavm::TypeCheckDll& d, void* vtable, GmodTypeCheckFn known, bool& all)
{
    memset(g_recorded, 0, sizeof g_recorded);
    gmod_set_jitevent(CountRecorded);
    gmod_set_typecheck(known);
    std::string out = RunScript(vm, dll, d, vtable);
    gmod_set_typecheck(nullptr);
    gmod_set_jitevent(nullptr);
    all = true;
    for (const luavm::TypeCheckSite& s : d.sites) all = all && g_recorded[s.type] > 0;
    return out;
}

// Before the swap: the stock VM with lua_shared's own methods against the new VM, calls made and calls recorded.
static int Test(const Vm& stock, const Vm& fresh)
{
    int bad = 0;
    auto expect = [&](bool ok, const wchar_t* dll, const char* what, const std::string& got)
    {
        if (ok) return;
        bad++;
        printf("  FAIL: %ls: %s%s%s\n", dll, what, got.empty() ? "" : ": ", got.c_str());
    };
    expect(luavm::IfaceKnown(g_stock), L"lua_shared.dll", "PushBool, IsType and SetState of its Lua interface are not the known build's", "");
    for (const luavm::TypeCheckDll& d : luavm::TypeCheckDlls)
    {
        HMODULE dll = Map(d.name);
        const bool known = dll && KnownBuild(dll, d);
        expect(known, d.name, "its five type checks are not the known build's", "");
        if (!known) continue;
        const std::string reference = RunScript(stock, dll, d, luavm::At(g_stock, luavm::IfaceVtableRva));
        expect(reference == Expected, d.name, "the stock VM gives", reference);
        const std::string made = RunScript(fresh, dll, d, Methods());
        expect(made == reference, d.name, "the new VM with every call made gives", made);
        bool all;
        const std::string recorded = RunRecorded(fresh, dll, d, Methods(), Mapped, all);
        expect(recorded == reference, d.name, "the new VM with the calls recorded as their results gives", recorded);
        expect(all, d.name, "not every one of the five had a call recorded as its result", "");
    }
    printf("type checks: %d failures over %zu game DLLs, each against the stock VM\n", bad, sizeof luavm::TypeCheckDlls / sizeof *luavm::TypeCheckDlls);
    return bad;
}

// After the swap, with lua_shared's own methods on the new VM: the module's TypeCheck (luavm.h) names exactly the
// five functions of each DLL, and with it the script gives what it gives with every call made.
static int Swapped()
{
    int bad = 0;
    auto expect = [&](bool ok, const wchar_t* dll, const char* what) { printf("  %s: %ls: %s\n", ok ? "ok" : "FAIL", dll, what); if (!ok) bad++; };
    const Vm fresh = NewVm();
    void* vtable = luavm::At(g_stock, luavm::IfaceVtableRva);
    for (const luavm::TypeCheckDll& d : luavm::TypeCheckDlls)
    {
        HMODULE dll = Map(d.name);
        if (!dll || !KnownBuild(dll, d)) { expect(false, d.name, "its five type checks are the known build's"); continue; }
        lua_State* L = luaL_newstate();
        Iface iface{ vtable, L };
        void** slot = reinterpret_cast<void**>(reinterpret_cast<char*>(L) + luavm::StateIface);
        *slot = &iface;
        bool named = true, others = false;
        GmodTypeCheck tc{};
        for (const luavm::TypeCheckSite& s : d.sites)
        {
            uint8_t* f = luavm::At(dll, static_cast<uint32_t>(s.code.rva));
            named = named && luavm::TypeCheck(L, reinterpret_cast<lua_CFunction>(f), &tc) && tc.type == s.type &&
                    tc.iface == reinterpret_cast<void**>(luavm::At(dll, d.iface)) && tc.base == &iface && tc.state == &iface.state;
            others = others || luavm::TypeCheck(L, reinterpret_cast<lua_CFunction>(f + 1), &tc);
        }
        others = others || luavm::TypeCheck(L, Flip, &tc);
        iface.vtable = Methods();   // a state whose interface is not lua_shared's
        others = others || luavm::TypeCheck(L, reinterpret_cast<lua_CFunction>(luavm::At(dll, static_cast<uint32_t>(d.sites[0].code.rva))), &tc);
        *slot = nullptr;
        lua_close(L);
        expect(named, d.name, "TypeCheck names its five functions, with their type and interface");
        expect(!others, d.name, "TypeCheck names no other function, and none in a state with another interface");
        const std::string made = RunScript(fresh, dll, d, vtable);
        expect(made == Expected, d.name, ("with every call made: " + made).c_str());
        bool all;
        const std::string recorded = RunRecorded(fresh, dll, d, vtable, luavm::TypeCheck, all);
        expect(recorded == Expected, d.name, ("with the calls recorded as their results: " + recorded).c_str());
        expect(all, d.name, "each of the five had a call recorded as its result");
    }
    return bad;
}
}

// An access violation names its place in lua_shared, so a crash in GMod's code can be found.
static LONG CALLBACK ReportFault(EXCEPTION_POINTERS* e)
{
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    auto at = reinterpret_cast<uintptr_t>(e->ExceptionRecord->ExceptionAddress), base = reinterpret_cast<uintptr_t>(g_stock);
    printf("\n[access violation at %s+%llX, reading %llX]\n", at - base < 0xC0000 ? "lua_shared" : "?",
           (unsigned long long)(at - base < 0xC0000 ? at - base : at), (unsigned long long)e->ExceptionRecord->ExceptionInformation[1]);
    return EXCEPTION_CONTINUE_SEARCH;
}

// ---- early install (vmdiff.exe --early, run as a child process) ----------------------------
// What the in-game module does with lua_vm=1: arm the loader notification before
// lua_shared.dll is loaded, so the swap goes in while the loader maps it, before its
// initialisation. The stock exports must then run the new VM.
static bool g_earlyOk;
static char g_earlyWhy[200];
static std::vector<unsigned char> g_earlyData;   // lua_shared's .data at the moment of the swap

static unsigned char* DataSection(HMODULE m, size_t& size)
{
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(reinterpret_cast<unsigned char*>(m) + reinterpret_cast<IMAGE_DOS_HEADER*>(m)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
        if (!memcmp(sec[i].Name, ".data", 6)) { size = sec[i].Misc.VirtualSize; return reinterpret_cast<unsigned char*>(m) + sec[i].VirtualAddress; }
    size = 0;
    return nullptr;
}

static void EarlyReport(bool ok, const char* why)
{
    g_earlyOk = ok;
    strcpy_s(g_earlyWhy, why);
    size_t n = 0;
    if (auto d = luavm::g_mod ? DataSection(luavm::g_mod, n) : nullptr) g_earlyData.assign(d, d + n);
}

static int EarlyChild()
{
    int bad = 0;
    auto expect = [&](bool ok, const char* what) { printf("  %s: %s\n", ok ? "ok" : "FAIL", what); if (!ok) bad++; };
    char why[200];
    expect(luavm::ArmOnLoad(EarlyReport, why, sizeof why), why);
    Vm stock{};
    if (!StockVm(stock)) return 2;   // loads lua_shared.dll: the notification fires in here
    printf("  swap at load: %s\n", g_earlyWhy);
    expect(g_earlyOk, "installed while the loader mapped lua_shared.dll");
    // lua_shared's initialisation (its CRT and static constructors) writes its .data after
    // the swap: proof the swap came first
    {
        size_t size = 0;
        auto d = DataSection(g_stock, size);
        size_t changed = 0;
        for (size_t i = 0; d && i < size && i < g_earlyData.size(); i++) changed += d[i] != g_earlyData[i];
        char msg[128]; snprintf(msg, sizeof msg, "before lua_shared's initialisation (%zu of %zu .data bytes written after the swap)", changed, size);
        expect(!g_earlyData.empty() && changed > 0, msg);
    }
    expect(*reinterpret_cast<void**>(luavm::At(g_stock, luavm::SharedRva)) == luavm::At(g_stock, luavm::SharedVtableRva),
           "lua_shared initialised normally afterwards");
    expect(!luavm::StatesExist(g_stock), "no GMod Lua state yet");
    std::string v = Run(stock, "return jit.version");
    expect(v == LUAJIT_VERSION, ("lua_shared's luaL_newstate gives " + v).c_str());
    // every case through the stock exports now equals the new VM linked in directly
    Vm fresh = NewVm();
    int same = 0, n = 0;
    for (const char* c : Cases) { n++; same += Run(stock, c) == Run(fresh, c); }
    char line[96]; snprintf(line, sizeof line, "%d of %d cases through lua_shared's exports equal the new VM", same, n);
    expect(same == n, line);
    bad += typechecks::Swapped();
    return bad ? 1 : 0;
}

static int EarlyTest()
{
    char why[200];
    bool refused = !luavm::ArmOnLoad(EarlyReport, why, sizeof why) && strstr(why, "loaded already");
    printf("early install: %s when lua_shared is loaded already (%s)\n", refused ? "refused" : "NOT refused", why);
    wchar_t self[MAX_PATH], cmd[MAX_PATH + 16];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    swprintf_s(cmd, L"\"%s\" --early", self);
    STARTUPINFOW si{ sizeof si };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(self, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) { printf("early install: cannot start the child\n"); return 1; }
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    printf("early install: %s (child exit %lu)\n", code == 0 ? "PASS" : "FAIL", code);
    return (code == 0 && refused) ? 0 : 1;
}

int wmain(int argc, wchar_t** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 1 && !wcscmp(argv[1], L"--early")) return EarlyChild();
    if (argc > 1 && !wcscmp(argv[1], L"--order")) return int(pairsorder::Hash(NewVm()));
    bool verbose = argc > 1 && !wcscmp(argv[1], L"-v");
    Vm stock{}, fresh = NewVm();
    if (!StockVm(stock)) return 2;
    AddVectoredExceptionHandler(1, ReportFault);
    int diff = 0, n = 0;
    for (const char* c : Cases)
    {
        n++;
        std::string a = Run(stock, c), b = Run(fresh, c);
        bool same = a == b;
        const char* why = same ? nullptr : KnownWhy(c);
        if (!same && !why) diff++;
        if (why && !verbose) continue;
        if (!same || verbose)
        {
            std::string shown = c;
            for (auto& ch : shown) if (ch == '\n') ch = '|';
            printf("%s %s\n   stock: %s\n   new:   %s\n", same ? "same" : why ? "KNOWN" : "DIFF", shown.c_str(), a.c_str(), b.c_str());
            if (why) printf("   (%s)\n", why);
        }
    }
    // JIT reach: report the trace counts, and the run must not fail in either VM
    for (const char* c : JitCases)
    {
        LARGE_INTEGER f, t0, t1, t2;
        uint32_t stockTraces = 0, freshTraces = 0;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        std::string a = RunJit(stock, c, stockTraces);
        QueryPerformanceCounter(&t1);
        std::string b = RunJit(fresh, c, freshTraces);
        QueryPerformanceCounter(&t2);
        double ms1 = 1000.0 * (t1.QuadPart - t0.QuadPart) / f.QuadPart, ms2 = 1000.0 * (t2.QuadPart - t1.QuadPart) / f.QuadPart;
        bool failed = a.find("error") != std::string::npos || b.find("error") != std::string::npos;
        if (failed) diff++;
        std::string shown(c, c + 60);
        printf("jit %s...\n   stock: %u traces, %.1f ms\n   new:   %u traces, %.1f ms (%.1fx)%s\n", shown.c_str(), stockTraces, ms1,
               freshTraces, ms2, ms1 / ms2, failed ? "  FAILED" : "");
        if (failed) printf("   stock: %s\n   new:   %s\n", a.c_str(), b.c_str());
    }
    printf("vmdiff: %d of %d cases differ\n", diff, n);
    diff += pairsorder::Test(stock, fresh);
    diff += luaapitest::Test(g_stock);
    diff += stitchtest::Test();
    diff += typechecks::Test(stock, fresh);
    diff += manytargets::Test();
    diff += gcport::Test(g_stock);
    diff += gcstab::Test(g_stock);
    diff += gcworkertest::Test(200000);
    diff += gcworkertest::TwoStates(200);
    // last: it redirects the stock exports, which the cases above call
    diff += vmslots::Test(g_stock, verbose);
    diff += EarlyTest();
    return diff ? 1 : 0;
}
