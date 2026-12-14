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
#include "lj_tab.h"
#include "lj_gmodapi.h"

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

/* -- Userdata off the finalizer walk -----------------------------------------
** The atomic GC phase walks every userdata (lj_gc_separateudata) to find those
** with a __gc metamethod; GMod makes hundreds of thousands of Vector/Angle
** between cycles, so that walk is the GC's longest pause. A userdata whose
** metatable has no __gc key at all cannot need a finalizer, so lua_setmetatable
** moves it to the ordinary object list, where the sweep still frees it. The
** metatable is watched (GMOD_GC_WATCHMT): if it gets a __gc key later, or a
** moved userdata gets another metatable with one, the moved userdata whose
** metatable has a __gc key go back before the next walk. Only the newest
** userdata is moved (GMod sets the metatable right after creating it), so the
** move is O(1); any other stays where it is, which is always correct.
*/
#define GMOD_GC_WATCHMT		0x80	/* GCtab.marked: a moved userdata uses it. */

LJ_FUNC void gmod_udata_setmt(lua_State *L, GCudata *ud);
LJ_FUNC void gmod_udata_recheck(global_State *g);

static LJ_AINLINE int gmod_hasgckey(global_State *g, GCtab *mt)
{
  return mt && lj_tab_getstr(mt, mmname_str(g, MM_gc)) != NULL;
}

/* -- JIT monitor ----------------------------------------------------------
** When set, called on the game thread each time a trace aborts at a bytecode
** position and LuaJIT raises its penalty there or blacklists it.
*/
typedef void (*GmodJitAbortFn)(const GmodJitAbort *a);
extern GmodJitAbortFn volatile gmod_jitabort;

/* -- Phase timers ---------------------------------------------------------
** When set (by the in-game module), called on the GC's thread with the TSC
** ticks a phase took. Cost when unset: one load per phase. The module may
** clear a hook from another thread: each use reads the pointer once.
*/
typedef void (*GmodGcTimer)(lua_State *L, int phase, uint64_t ticks);
extern GmodGcTimer volatile gmod_gctimer;
LJ_FUNC uint64_t gmod_ticks(void);
static LJ_AINLINE void gmod_gctime(lua_State *L, int phase, uint64_t ticks)
{
  GmodGcTimer fn = gmod_gctimer;
  if (fn) fn(L, phase, ticks);
}
/* Start a timer v; GMOD_TLAP reports the time since then (or the last lap). */
#define GMOD_TSTART(v)	uint64_t v = gmod_gctimer ? gmod_ticks() : 0
#define GMOD_TLAP(v, phase) \
  if (v) { uint64_t t_ = gmod_ticks(); gmod_gctime(L, (phase), t_ - v); v = t_; }

#endif
#endif
