/*
** LUAJIT_GMOD (set by native/luajit-msvcbuild.bat) builds the VM with these changes.
**
** gthruster64: what GMod's lua_shared.dll changes in the VM, ported to LuaJIT 2.1.
** Each change is marked "gthruster64:" where it is made and names the function of
** the stock lua_shared (rva) it reproduces.
**
** GMod keeps its ILuaBase* in lua_State (gmod_luabase, +0x78). The VM calls three
** of its virtual functions, by vtable slot:
**   50  SetState(lua_State *)
**   53  PushUserType(void *data, int type)
**   101 Msg(const char *fmt, ...)   (ILuaInterface)
*/
#ifndef _LJ_GMOD_H
#define _LJ_GMOD_H

#include "lj_obj.h"

#if LUAJIT_GMOD

#define GMOD_TYPE_USERDATA	7	/* GarrysMod::Lua::Type::UserData */
#define GMOD_UDATA_MIN		16	/* sizeof(ILuaBase::UserData) */

extern int gmod_metaid;		/* lj_gmod.c */

static LJ_AINLINE void **gmod_vtable(void *lb) { return *(void ***)lb; }

static LJ_AINLINE void gmod_setstate(void *lb, lua_State *L)
{
  ((void (*)(void *, lua_State *))gmod_vtable(lb)[50])(lb, L);
}

static LJ_AINLINE void gmod_pushusertype(void *lb, void *data, int type)
{
  ((void (*)(void *, void *, int))gmod_vtable(lb)[53])(lb, data, type);
}

static LJ_AINLINE void gmod_msg(void *lb, const char *s, size_t len)
{
  ((void (*)(void *, const char *, ...))gmod_vtable(lb)[101])(lb, "%.*s", (int)len, s);
}

#endif
#endif
