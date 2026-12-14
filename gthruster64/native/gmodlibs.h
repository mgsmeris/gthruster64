// The standard libraries as GMod's lua_shared opens them (luaL_openlibs there), rebuilt on
// LuaJIT 2.1. Every rule below comes from the stock VM, compared key by key in vmdiff.exe:
//   globals   no io, dofile, load, loadfile, loadstring, require
//   os        only clock, date, difftime, time
//   package   no path, cpath, loadlib, searchpath; preload and loaders empty;
//             loaded has jit.util
//   string    gfind (= gmatch), math: mod (= fmod), as LuaJIT 2.1.0-beta3 had them
//   jit       util as a field (beta3 had it built in; 2.1 keeps it in package.preload),
//             no security
#pragma once
extern "C" {
#include "obj/luajit/src/lua.h"
#include "obj/luajit/src/lauxlib.h"
#include "obj/luajit/src/lualib.h"
}
#include <cstring>

namespace gmodlibs
{
inline void DropFields(lua_State* L, int idx, const char* const* names)
{
    for (; *names; names++) { lua_pushnil(L); lua_setfield(L, idx, *names); }
}

// Keeps only the listed keys of the table at the top of the stack.
inline void KeepOnly(lua_State* L, const char* const* keep)
{
    int t = lua_gettop(L);
    lua_newtable(L);   // keys to drop, collected first: no table changes while traversing
    int drop = lua_gettop(L), n = 0;
    lua_pushnil(L);
    while (lua_next(L, t))
    {
        lua_pop(L, 1);
        bool kept = false;
        if (lua_type(L, -1) == LUA_TSTRING)
            for (const char* const* k = keep; *k; k++) if (!strcmp(lua_tostring(L, -1), *k)) kept = true;
        if (!kept) { lua_pushvalue(L, -1); lua_rawseti(L, drop, ++n); }
    }
    for (int i = 1; i <= n; i++) { lua_rawgeti(L, drop, i); lua_pushnil(L); lua_rawset(L, t); }
    lua_pop(L, 1);
}

inline void Alias(lua_State* L, const char* lib, const char* name, const char* of)
{
    lua_getglobal(L, lib);
    lua_getfield(L, -1, of);
    lua_setfield(L, -2, name);
    lua_pop(L, 1);
}

inline void OpenLibs(lua_State* L)
{
    luaL_openlibs(L);

    static const char* const globals[] = { "io", "dofile", "load", "loadfile", "loadstring", "require", nullptr };
    DropFields(L, LUA_GLOBALSINDEX, globals);

    lua_getglobal(L, "os");
    static const char* const os[] = { "clock", "date", "difftime", "time", nullptr };
    KeepOnly(L, os);
    lua_pop(L, 1);

    Alias(L, "string", "gfind", "gmatch");
    Alias(L, "math", "mod", "fmod");

    // jit.util: run its preload entry once and keep the result on jit
    lua_getglobal(L, "jit");
    lua_getglobal(L, "package");
    lua_getfield(L, -1, "preload");
    lua_getfield(L, -1, "jit.util");
    if (lua_isfunction(L, -1))
    {
        lua_pushstring(L, "jit.util");
        if (lua_pcall(L, 1, 1, 0) == 0)
        {
            lua_getfield(L, -3, "loaded");
            lua_pushvalue(L, -2);
            lua_setfield(L, -2, "jit.util");
            lua_pop(L, 1);
            lua_setfield(L, -4, "util");
        }
        else lua_pop(L, 1);
    }
    else lua_pop(L, 1);
    lua_pop(L, 1);                                  // preload
    lua_newtable(L); lua_setfield(L, -2, "preload");  // empty, as stock
    lua_newtable(L); lua_setfield(L, -2, "loaders");  // empty, as stock
    static const char* const package[] = { "path", "cpath", "loadlib", "searchpath", nullptr };
    DropFields(L, lua_gettop(L), package);
    lua_getfield(L, -1, "loaded");
    static const char* const loaded[] = { "io", nullptr };
    DropFields(L, lua_gettop(L), loaded);
    lua_pop(L, 2);                                  // loaded, package
    static const char* const jit[] = { "security", nullptr };
    DropFields(L, lua_gettop(L), jit);
    lua_pop(L, 1);                                  // jit
}
}
