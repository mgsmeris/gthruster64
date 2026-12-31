// Call sites with many targets (lj_record.c, rec_call_manytargets): a dispatcher like hook.Call runs hundreds of handlers, compiled,
// and each program must give what the interpreter gives: results, errors, tracebacks, what debug.* sees of the callers, coroutines
// that wait inside a handler, and handlers that flush, collect or change the list. Included by vmdiff.cpp and by gcassert.cpp (the
// same on a VM with LuaJIT's assertions).
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace manytargets
{
// Handlers h[1..n], each a function of its own as an addon's are, and `call`, which runs a list of them the way hook.Call does.
inline constexpr const char* Prelude = R"LUA(
local log, sum = {}, 0
local function note(...)
    local t = {...}
    for i = 1, select('#', ...) do t[i] = type(t[i]) == 'table' and 'table' or type(t[i]) == 'function' and 'function' or tostring(t[i]) end
    log[#log + 1] = table.concat(t, ' ')
end
local function make(body, i)
    local f = assert(loadstring('local I, note, act, sum = ... return function(a, b, c, ...) ' .. body .. ' end', '=h' .. i))
    return f(i, note, act, function(v) sum = (sum * 3 + v) % 1000003 end)
end
local function many(n, body) local t = {} for i = 1, n do t['h' .. i] = make(body, i) end return t end
local function call(list, ...)
    local a, b, c
    for k, v in pairs(list) do
        a, b, c = v(...)
        if a ~= nil then return a, b, c end
    end
end
local function done() note(sum) return table.concat(log, '\n') end
)LUA";

struct Program { const char* name; const char* text; bool stitched = true; };
inline constexpr Program Programs[] =
{
    { "numbers and types of arguments", R"(
local list = many(60, 'sum(I + (tonumber(a) or 1) + (tonumber(b) or 2) + select("#", ...))')
for i = 1, 200 do
    call(list) call(list, i) call(list, i, nil) call(list, nil, i, nil, nil) call(list, 'x', i, {}, 1, 2, 3)
    if i % 20 == 0 then call(list, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, i) call(list, unpack({}, 1, 150)) end
end
return done())" },
    { "numbers of results", R"(
local list, n = {}, 0
for i = 1, 40 do
    local r = {} for j = 1, i % 5 do r[j] = j == 2 and 'nil' or 'I + ' .. j end
    list[i] = make('sum(I) return ' .. table.concat(r, ', '), i)
end
for r = 1, 200 do for i = 1, 40 do
    local v = list[i]
    v(r)
    local a = v(r)
    local a1, b1, c1, d1, e1 = v(r)
    local t = { r, v(r) }
    n = n + (t[2] or 0) + select('#', v(r)) + math.max(0, r, tonumber(a) or 0)
    if r % 50 == 0 then note(i, a, a1, b1, c1, d1, e1, t[4], n) end
end end
return done())" },
    { "a handler that answers", R"(
local list = many(50, 'sum(I) if (a + I) % 97 == 0 then return I, nil, a end')
for i = 1, 400 do local a, b, c = call(list, i) if a then note(i, a, b, c) end end
return done())" },
    { "closures of one function", R"(
local list = {}
for i = 1, 60 do list[i] = function(a) sum = (sum * 3 + a * i) % 1000003 end end
for i = 1, 300 do call(list, i) end
return done())", false },   // one target: traces are specialised to what the closures share
    { "C and built-in functions, callable tables", R"(
local list = many(20, 'sum(I) return nil')
for i = 1, 20 do list['m' .. i] = setmetatable({}, { __call = make('sum(I + type(a):len() + b)', 100 + i) }) end
local fast = { math.max, math.min, act, tostring, type, string.len, string.rep, select, rawequal, math.abs, string.byte }
for i = 1, 300 do
    call(list, i)
    for j = 1, #fast do local v = fast[j] local a, b = v(i, i + j) sum = (sum * 3 + #tostring(a) + #tostring(b)) % 1000003 end
    if i % 60 == 0 then for j = 1, #fast do local v = fast[j] note(j, v(i, j)) end end
end
return done())" },
    { "errors", R"(
local list = many(40, 'sum(I) if (a + I) % 211 == 0 then error("bad " .. I) elseif (a + I) % 223 == 0 then local x = a.b.c elseif (a + I) % 227 == 0 then error({}) end')
for i = 1, 500 do
    local ok, err = pcall(call, list, i)
    if not ok then note(i, err) end
    ok, err = xpcall(function() call(list, i + 1000) end, debug.traceback)
    if not ok then note(i, err) end
end
list.bad = 5
for i = 1, 100 do local ok, err = pcall(call, list, 100000 + i) note(ok, err) end
return done())" },
    { "what debug sees", R"(
local list = many(40, [[
    if a % 90 == I then
        note(debug.traceback('at ' .. a))
        for level = 0, 5 do
            local d = debug.getinfo(level, 'nSlu')
            if d then note(level, d.name, d.namewhat, d.what, d.short_src, d.currentline, d.linedefined, d.nups) end
        end
        for level = 1, 3 do for slot = -3, 24 do
            note(level, slot, select('#', debug.getlocal(level, slot)), debug.getlocal(level, slot))
        end end
        note(debug.getinfo(2, 'f').func == debug.getinfo(2, 'f').func)
    end
    sum(I)]])
for i = 1, 400 do call(list, i, 'second') end
return done())" },
    { "locals of the caller are changed", R"(
local list = many(30, 'sum(I + b) if a % 50 == I then for s = 1, 12 do local n = debug.getlocal(2, s) if n == "extra" then debug.setlocal(2, s, a) end end end')
local function run(i) local extra, r = 0, 0 for k, v in pairs(list) do v(i, extra) r = r + extra end return r end
for i = 1, 400 do sum = (sum + run(i)) % 1000003 end
return done())" },
    { "every slot of the caller is written", R"(
local list = many(30, 'sum(I) if a > 100 and a % 40 == I then local t = {} for s = 1, 40 do t[s] = tostring(debug.setlocal(2, s, nil)) end note(unpack(t)) coroutine.yield() end')
for i = 1, 400 do coroutine.resume(coroutine.create(call), list, i, 2, 3) end   -- one that waits is never resumed
return done())" },
    { "coroutines that wait in a handler", R"(
local list = many(40, 'sum(I) if (a + I) % 37 == 0 then b = coroutine.yield(I, a) sum(b) end')
local waiting = {}
for i = 1, 400 do
    local co = coroutine.create(call)
    local ok, x, y = coroutine.resume(co, list, i)
    if coroutine.status(co) == 'suspended' then waiting[#waiting + 1] = co end
    if #waiting > 7 then
        local w = table.remove(waiting, i % 7 + 1)
        local ok2, x2, y2 = coroutine.resume(w, i)
        note(i, ok2, x2, y2, coroutine.status(w))
        if coroutine.status(w) == 'suspended' then waiting[#waiting + 1] = w end
    end
    if i == 250 or i == 330 then jit.flush() collectgarbage() end
end
return done())" },
    { "flush and collect in a handler", R"(
local list = many(40, 'sum(I) if a % 60 == I then jit.flush() elseif a % 61 == I then collectgarbage() elseif a % 62 == I then jit.flush() collectgarbage() end')
list.f, list.g = nil, nil
for i = 1, 600 do call(list, i) if i % 100 == 0 then list['f' .. i] = i % 200 == 0 and jit.flush or act end end
return done())" },
    { "the list changes under way", R"(
collectgarbage('stop')   -- a name collected and made again takes another place in the order of pairs()
local list = many(40, 'sum(I) if a % 45 == I then b["h" .. I] = nil elseif a % 46 == I then b["h" .. (I % 40 + 1)] = nil end')
for i = 1, 500 do
    call(list, i, list)
    if i % 30 == 0 then for j = 1, 40 do list['h' .. j] = make('sum(I * ' .. i .. ') if a % 45 == I then b["h" .. I] = nil end', j) end end
end
return done())" },
    { "dispatch within dispatch", R"(
local inner = many(30, 'sum(I + a)')
local list = many(30, 'sum(I) if I % 7 == 0 then b(c, a) end')
list.outer = function(a, f, l) if a % 5 == 0 then f(l, a) end end
for i = 1, 300 do call(list, i, call, inner) end
local function deep(n) if n > 0 then call(list, n, call, inner) return 1 + deep(n - 1) end return 0 end
note(deep(150))
local down
down = many(12, 'sum(I) if a > 0 and I == a % 12 + 1 then b(c, a - 1, b, c) end')
for i = 1, 60 do call(down, i, call, down) end
return done())" },
    { "stacks that have to grow", R"(
local list = many(40, 'local x, y, z = a, b, c sum(I + x + select("#", ...))')
for i = 1, 200 do call(list, i, 2, 3) end
local fill = {}
for n = 0, 60 do
    local names = {} for j = 1, n + 1 do names[j] = 'l' .. j end
    fill[n] = loadstring('local call, list = ... return function(i) local ' .. table.concat(names, ', ') .. ' = i call(list, i, ' ..
                         string.rep('i, ', n % 8) .. '1) return l1 end')(call, list)
end
for r = 1, 6 do for n = 0, 60 do sum = (sum + coroutine.wrap(fill[n])(n * r)) % 1000003 end end
return done())" },
    { "more arguments than the caller has slots", R"(
local list, n = {}, {}
for i = 1, 40 do list[i] = make('sum(I + a)', i) end
for i = 1, 60 do n[i] = i end
local function one(f, ...) f(...) end
local function two(f, ...) one(f, ...) end
local run = loadstring('local two = ... return function(f) two(f, ' .. table.concat(n, ', ') .. ') return 1 end')(two)
for i = 1, 600 do run(list[i % 40 + 1]) end
for depth = 1, 190 do   -- on a new stack, which ends anywhere in the frames
    local names = {} for j = 1, depth do names[j] = 'l' .. j end
    coroutine.wrap(loadstring('local run = ... return function(f) local ' .. table.concat(names, ', ') .. ' = 1 local r = run(f) return r end')(run))(list[depth % 40 + 1])
end
return done())" },
    { "a runaway recursion", R"(
local list = many(20, 'sum(I) if I == 5 and a then return b(c, a, b, c) end')
for i = 1, 200 do call(list) end
local ok, err = pcall(call, list, 1, call, list)
note(ok, (tostring(err):gsub('^[^:]*:%d+: ', '')))
sum = 0
for i = 1, 200 do call(list) end
return done())" },
};

inline uint64_t g_calls;                    // recorded at a call site with many targets
inline void CountCalls(const GmodJitEvent* e) { g_calls += e->kind == GMOD_JE_MANYCALL; }
inline int Act(lua_State* L) { return lua_gettop(L) > 1 ? 0 : 1; }

// loadstring, which the game's VM lacks.
inline int LoadString(lua_State* L)
{
    size_t size;
    const char* text = luaL_checklstring(L, 1, &size);
    if (!luaL_loadbuffer(L, text, size, luaL_optstring(L, 2, "=text"))) return 1;
    lua_pushnil(L);
    lua_insert(L, -2);
    return 2;
}

// Every block has room behind it that nothing may write to.
constexpr size_t Behind = 512;
constexpr unsigned char Unwritten = 0xCC;
inline uint64_t g_overruns;
inline void* Allocate(void*, void* block, size_t oldSize, size_t newSize)
{
    if (block)
    {
        const auto end = static_cast<const unsigned char*>(block) + oldSize;
        g_overruns += std::any_of(end, end + Behind, [](unsigned char c) { return c != Unwritten; });
    }
    if (!newSize) { free(block); return nullptr; }
    const auto grown = static_cast<unsigned char*>(realloc(block, newSize + Behind));
    if (grown) memset(grown + newSize, Unwritten, Behind);
    return grown;
}

inline std::string Run(const Program& program, bool compiled)
{
    lua_State* L = lua_newstate(Allocate, nullptr);
    luaL_openlibs(L);
    lua_register(L, "act", Act);
    lua_register(L, "loadstring", LoadString);
    luaJIT_setmode(L, 0, compiled ? LUAJIT_MODE_ON : LUAJIT_MODE_OFF);
    if (compiled) luaL_dostring(L, "jit.opt.start('hotloop=8', 'hotexit=2')");
    const std::string text = std::string(Prelude) + program.text;
    std::string result;
    if (luaL_loadbuffer(L, text.c_str(), text.size(), "=program") || lua_pcall(L, 0, 1, 0)) result = "error: ";
    result += lua_tostring(L, -1) ? lua_tostring(L, -1) : "no text";
    lua_close(L);
    return result;
}

inline int Test()
{
    int bad = 0;
    for (const Program& program : Programs)
    {
        const std::string want = Run(program, false);
        g_calls = g_overruns = 0;
        gmod_set_jitevent(CountCalls);
        const std::string got = Run(program, true);
        gmod_set_jitevent(nullptr);
        if (g_overruns) { bad++; printf("  FAIL: %s: %llu blocks written to behind their end\n", program.name, static_cast<unsigned long long>(g_overruns)); }
        const bool same = got == want && want.rfind("error: ", 0) != 0;
        if (same && (g_calls > 0) == program.stitched) continue;
        bad++;
        size_t at = 0;
        while (at < got.size() && at < want.size() && got[at] == want[at]) at++;
        const size_t from = got.rfind('\n', at) == std::string::npos ? 0 : got.rfind('\n', at);
        printf("  FAIL: %s: %s\n    compiled:    %.300s\n    interpreted: %.300s\n", program.name, same ? "calls stitched or not, against expectation" : "other results",
               got.c_str() + (from < got.size() ? from : 0), want.c_str() + (from < want.size() ? from : 0));
    }
    printf("call sites with many targets: %d of %zu programs differ\n", bad, std::size(Programs));
    return bad;
}
}
