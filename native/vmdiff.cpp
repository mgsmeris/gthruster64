// Differential test of the new VM (LuaJIT 2.1 from third_party, statically linked) against
// GMod's stock lua_shared.dll: every case runs in both, and the results or error messages
// must be identical. Exit code 0 only when no case differs.
//   vmdiff.exe            run all cases, print the differing ones
//   vmdiff.exe -v         print every case
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include "obj/luajit/src/lua.h"
#include "obj/luajit/src/lauxlib.h"
#include "obj/luajit/src/lualib.h"
}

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
};

static Vm NewVm()
{
    return { "new", luaL_newstate, luaL_openlibs, luaL_loadbuffer, lua_pcall, lua_tolstring, lua_gettop, lua_settop, lua_type, lua_close };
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

static bool StockVm(Vm& vm)
{
    SetDllDirectoryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64");
    HMODULE m = LoadLibraryW(L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\bin\\win64\\lua_shared.dll");
    if (!m) { printf("stock lua_shared: load failed (%lu)\n", GetLastError()); return false; }
    g_stock = m;
    vm.name = "stock";
    return Get(m, "luaL_newstate", vm.newstate) & Get(m, "luaL_openlibs", vm.openlibs) & Get(m, "luaL_loadbuffer", vm.loadbuffer) &
           Get(m, "lua_pcall", vm.pcall) & Get(m, "lua_tolstring", vm.tolstring) & Get(m, "lua_gettop", vm.gettop) &
           Get(m, "lua_settop", vm.settop) & Get(m, "lua_type", vm.type) & Get(m, "lua_close", vm.close);
}

// "compile error: <msg>", "runtime error: <msg>" or the results joined by ", "
// (each through tostring, so types show as their usual text).
static std::string Run(const Vm& vm, const char* chunk)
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
    "local o = {} for k in pairs(jit.opt or {}) do o[#o+1] = k end table.sort(o) return jit.version, jit.arch, table.concat(o, ',')",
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
};

// Differences that are intended: the case prefix, and why it may differ.
static const struct { const char* prefix; const char* why; } Known[] = {
    { "local o = {} for k in pairs(jit.opt", "jit.version names the real VM (LuaJIT 2.1 rolling)" },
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
// worst positions in game). Each chunk runs hot, then returns the number of live traces
// and the result, so both VMs must agree on the result and the new one should compile.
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

static std::string RunJit(const Vm& vm, const char* body)
{
    std::string chunk = std::string("for rep = 1, 10 do ") + body + " end" +
        " local tr = 0 for i = 1, 10000 do if jit.util.traceinfo(i) then tr = tr + 1 end end return tr";
    return Run(vm, chunk.c_str());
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
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        std::string a = RunJit(stock, c);
        QueryPerformanceCounter(&t1);
        std::string b = RunJit(fresh, c);
        QueryPerformanceCounter(&t2);
        double ms1 = 1000.0 * (t1.QuadPart - t0.QuadPart) / f.QuadPart, ms2 = 1000.0 * (t2.QuadPart - t1.QuadPart) / f.QuadPart;
        bool failed = a.find("error") != std::string::npos || b.find("error") != std::string::npos;
        if (failed) diff++;
        std::string shown(c, c + 60);
        printf("jit %s...\n   stock: %s traces, %.1f ms\n   new:   %s traces, %.1f ms (%.1fx)%s\n", shown.c_str(), a.c_str(), ms1,
               b.c_str(), ms2, ms1 / ms2, failed ? "  FAILED" : "");
    }
    printf("vmdiff: %d of %d cases differ\n", diff, n);
    diff += pairsorder::Test(stock, fresh);
    diff += luaapitest::Test(g_stock);
    diff += stitchtest::Test();
    diff += gcport::Test(g_stock);
    diff += gcstab::Test(g_stock);
    diff += gcworkertest::Test(200000);
    diff += gcworkertest::TwoStates(200);
    // last: it redirects the stock exports, which the cases above call
    diff += vmslots::Test(g_stock, verbose);
    diff += EarlyTest();
    return diff ? 1 : 0;
}
