// The Lua C API's reading functions, the stock VM's against ours: every kind of stack index, string keys that are there, are nil or are
// missing, __index in every form with its errors, and strings that differ in one byte. A state of each VM is asked the same questions
// and the answers, written down as text, must be equal. Included by vmdiff.cpp.
#pragma once
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>

namespace luaapitest
{
struct Api
{
    decltype(&luaL_newstate) newstate;
    decltype(&luaL_openlibs) openlibs;
    decltype(&lua_close) close;
    decltype(&luaL_loadbuffer) loadbuffer;
    decltype(&lua_pcall) pcall;
    decltype(&lua_gettable) gettable;
    decltype(&lua_getfield) getfield;
    decltype(&lua_rawget) rawget;
    decltype(&lua_gettop) gettop;
    decltype(&lua_settop) settop;
    decltype(&lua_type) type;
    decltype(&lua_tolstring) tolstring;
    decltype(&lua_toboolean) toboolean;
    decltype(&lua_pushvalue) pushvalue;
    decltype(&lua_pushlstring) pushlstring;
    decltype(&lua_pushcclosure) pushcclosure;
    decltype(&lua_pushnumber) pushnumber;
    decltype(&lua_rawequal) rawequal;
    decltype(&lua_setfield) setfield;
    decltype(&lua_replace) replace;
};
inline Api g_api;           // the one Answers() asks
inline std::string g_answers;

inline Api Linked()
{
    return { luaL_newstate, luaL_openlibs, lua_close, luaL_loadbuffer, lua_pcall, lua_gettable, lua_getfield, lua_rawget, lua_gettop, lua_settop, lua_type,
             lua_tolstring, lua_toboolean, lua_pushvalue, lua_pushlstring, lua_pushcclosure, lua_pushnumber, lua_rawequal, lua_setfield, lua_replace };
}
inline bool Stock(HMODULE module, Api& api)
{
    bool found = true;
    const auto get = [&](auto& function, const char* name)
    {
        function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(module, name));
        found &= function != nullptr;
    };
    get(api.newstate, "luaL_newstate"); get(api.openlibs, "luaL_openlibs"); get(api.close, "lua_close"); get(api.loadbuffer, "luaL_loadbuffer");
    get(api.pcall, "lua_pcall"); get(api.gettable, "lua_gettable"); get(api.getfield, "lua_getfield"); get(api.rawget, "lua_rawget");
    get(api.gettop, "lua_gettop"); get(api.settop, "lua_settop"); get(api.type, "lua_type"); get(api.tolstring, "lua_tolstring");
    get(api.toboolean, "lua_toboolean"); get(api.pushvalue, "lua_pushvalue"); get(api.pushlstring, "lua_pushlstring");
    get(api.pushcclosure, "lua_pushcclosure"); get(api.pushnumber, "lua_pushnumber"); get(api.rawequal, "lua_rawequal");
    get(api.setfield, "lua_setfield"); get(api.replace, "lua_replace");
    return found;
}

inline void Note(const char* format, ...)
{
    char line[256];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    g_answers += line;
}
// The value at an index, without its address.
inline void NoteValue(lua_State* L, int index)
{
    const int type = g_api.type(L, index);
    Note("%d", type);
    if (type == LUA_TBOOLEAN) Note(":%d", g_api.toboolean(L, index));
    if (type == LUA_TSTRING || type == LUA_TNUMBER)
    {
        g_api.pushvalue(L, index);          // lua_tolstring would turn the number itself into a string
        Note(":%.80s", g_api.tolstring(L, -1, nullptr));
        g_api.settop(L, -2);
    }
    Note(" ");
}

inline constexpr char Objects[] = R"(
local plain = { x = 1, name = 'n', empty = '', no = false, [1] = 'one', [2.5] = 'half', [true] = 'yes', gone = 5 }
plain.gone = nil
for i = 1, 300 do plain['key' .. i] = i plain[('k'):rep(i % 40) .. i] = -i end
for i = 1, 300, 7 do plain['key' .. i] = nil end
local behind = { behind = 'found', gone = 'also behind', key1 = 'key behind' }
local function with(mt) return setmetatable({ x = 2, no = false }, mt) end
local loop = {} setmetatable(loop, { __index = loop })
local deep = behind for i = 1, 20 do deep = setmetatable({}, { __index = deep }) end
local calls = 0
local function name(k) return type(k) == 'table' and 'a table' or tostring(k) end
objects = { plain, {}, with({}), with({ __index = behind }), with({ __index = setmetatable({}, { __index = behind }) }), deep,
  with({ __index = function(t, k) calls = calls + 1 return name(k) .. calls, 'dropped' end }),
  with({ __index = function(t, k) error('thrown for ' .. name(k)) end }), with({ __index = 7 }), with({ __index = type }),
  loop, 'a string', 12, true, function() end }
keys = { 'x', 'name', 'empty', 'no', 'gone', 'key1', 'key2', 'key299', 'behind', 'missing', '', 'len', 1, 2, 2.5, 0/0, true, plain }
)";

enum class Getter { Table, Field, Raw };

// Upvalues: object, key. Asks one getter, through a negative or a positive index, and notes what it leaves on the stack.
template <Getter G, bool Negative> int Ask(lua_State* L)
{
    g_api.settop(L, 0);
    g_api.pushvalue(L, lua_upvalueindex(1));
    if constexpr (G == Getter::Field) g_api.getfield(L, Negative ? -1 : 1, g_api.tolstring(L, lua_upvalueindex(2), nullptr));
    else
    {
        g_api.pushvalue(L, lua_upvalueindex(2));
        if constexpr (G == Getter::Raw) g_api.rawget(L, Negative ? -2 : 1);
        else g_api.gettable(L, Negative ? -2 : 1);
    }
    NoteValue(L, -1);
    Note("top %d ", g_api.gettop(L));
    return 0;
}

// Two upvalues and five values on the stack: what every index means, the pseudo indices and those with nothing behind them too.
inline int AskIndices(lua_State* L)
{
    for (int index : { 1, 2, 3, 4, 5, 6, 7, 100, 8000, -1, -2, -3, -4, -5, LUA_REGISTRYINDEX, LUA_ENVIRONINDEX, LUA_GLOBALSINDEX, lua_upvalueindex(1),
                       lua_upvalueindex(2), lua_upvalueindex(3), lua_upvalueindex(200) })
    {
        Note("%d=", index);
        NoteValue(L, index);
    }
    for (int table : { LUA_REGISTRYINDEX, LUA_ENVIRONINDEX, LUA_GLOBALSINDEX })
        for (const char* key : { "here", "_G", "_LOADED", "absent" })
        {
            g_api.getfield(L, table, key);
            NoteValue(L, -1);
            g_api.settop(L, -2);
            g_api.pushlstring(L, key, strlen(key));
            g_api.gettable(L, table);
            NoteValue(L, -1);
            g_api.settop(L, -2);
        }
    g_api.pushnumber(L, 77);
    g_api.replace(L, 2);
    NoteValue(L, 2);
    Note("top %d ", g_api.gettop(L));
    return 0;
}

// Strings of 1 to 40 bytes, each made twice and once for every byte that differs: interned, two are the same object or are not.
inline void AskStrings(lua_State* L)
{
    for (size_t length = 1; length <= 40; length++)
    {
        char text[48], other[48];
        for (size_t i = 0; i < length; i++) text[i] = other[i] = char('a' + i * 7 % 26);
        g_api.pushlstring(L, text, length);
        g_api.pushlstring(L, other, length);
        Note("%d", g_api.rawequal(L, -1, -2));
        g_api.settop(L, -2);
        for (size_t at = 0; at < length; at++)
            for (const char change : { '\x01', '\x80', text[at] })       // the last makes it a zero
            {
                other[at] = char(text[at] ^ change);
                g_api.pushlstring(L, other, length);
                size_t got = 0;
                const char* back = g_api.tolstring(L, -1, &got);
                Note("%d%d", g_api.rawequal(L, -1, -2), got == length && !memcmp(back, other, length) && !back[length]);
                g_api.settop(L, -2);
                other[at] = text[at];
            }
        g_api.settop(L, -2);
    }
}

inline std::string Answers(const Api& api)
{
    g_api = api;
    g_answers.clear();
    lua_State* L = g_api.newstate();
    g_api.openlibs(L);
    if (g_api.loadbuffer(L, Objects, strlen(Objects), "=objects") || g_api.pcall(L, 0, 0, 0)) return std::string("error: ") + g_api.tolstring(L, -1, nullptr);

    const auto call = [&]
    {
        if (g_api.pcall(L, 0, 0, 0)) { Note("error %.200s", g_api.tolstring(L, -1, nullptr)); g_api.settop(L, -2); }
        Note("top %d\n", g_api.gettop(L));
    };
    g_api.getfield(L, LUA_GLOBALSINDEX, "objects");
    g_api.getfield(L, LUA_GLOBALSINDEX, "keys");
    for (int object = 1; object <= 15; object++)
        for (int key = 1; key <= 18; key++)
        {
            Note("object %d key %d: ", object, key);
            const auto ask = [&](lua_CFunction function)
            {
                g_api.pushnumber(L, object); g_api.gettable(L, 1);
                g_api.pushnumber(L, key); g_api.gettable(L, 2);
                g_api.pushcclosure(L, function, 2);
                call();
            };
            ask(Ask<Getter::Table, true>);
            ask(Ask<Getter::Table, false>);
            if (key <= 12) { ask(Ask<Getter::Field, true>); ask(Ask<Getter::Field, false>); }
            if (object <= 11) { ask(Ask<Getter::Raw, true>); ask(Ask<Getter::Raw, false>); }      // rawget wants a table
        }
    g_api.settop(L, 0);

    g_api.pushnumber(L, 5);
    g_api.setfield(L, LUA_REGISTRYINDEX, "here");
    g_api.pushlstring(L, "a global", 8);
    g_api.setfield(L, LUA_GLOBALSINDEX, "here");
    g_api.pushnumber(L, 1.5);
    g_api.pushlstring(L, "upvalue", 7);
    g_api.pushcclosure(L, AskIndices, 2);
    for (int i = 1; i <= 5; i++) g_api.pushnumber(L, i * 11);
    if (g_api.pcall(L, 5, 0, 0)) Note("error %s", g_api.tolstring(L, -1, nullptr));
    AskStrings(L);
    g_api.close(L);
    return g_answers;
}

inline int Test(HMODULE stockDll)
{
    Api stock;
    if (!Stock(stockDll, stock)) { printf("C API: exports are missing\n"); return 1; }
    const std::string want = Answers(stock), got = Answers(Linked());
    const bool same = want == got && want.rfind("error: ", 0) != 0;
    printf("C API: %zu bytes of answers about indices, fields and strings, %s\n", want.size(), same ? "the same as the stock VM's" : "DIFFERENT");
    if (same) return 0;
    size_t at = 0;
    while (at < want.size() && at < got.size() && want[at] == got[at]) at++;
    const size_t line = at ? want.rfind('\n', at - 1) + 1 : 0;
    printf("   stock: %.300s\n   ours:  %.300s\n", want.c_str() + line, got.c_str() + (std::min)(line, got.size()));
    return 1;
}
}
