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

/* -- The VM thread -------------------------------------------------------
** LuaJIT 2.1 runs __gc finalizers and VM event handlers on a thread of its own
** (g->vmthref); beta3, which GMod ships, ran them on the running thread. The VM
** thread is made inside luaL_newstate, before GMod stores its ILuaBase* in the
** main thread (stock aad0), so its +0x78 stays null, and every GMod binding
** reads it first: a __gc in a GMod binding crashed. Before such a call the VM
** thread gets the ILuaBase*; afterwards the interface points at the running
** thread again (the binding's prologue made it the VM thread), as it did when
** beta3 ran the call on that thread.
*/
static LJ_AINLINE void gmod_vmthread_enter(lua_State *VL, lua_State *L)
{
  global_State *g = G(VL);
  VL->gmod_luabase = L && L->gmod_luabase ? L->gmod_luabase :
					     mainthread(g)->gmod_luabase;
}

/* L may be null (no running thread while lua_close runs handlers). */
static LJ_AINLINE void gmod_vmthread_leave(lua_State *VL, lua_State *L)
{
  if (L && VL->gmod_luabase) gmod_setstate(VL->gmod_luabase, L);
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

/* Recorder events for JIT coverage (lj_trace.c). Cost when unset: one load
** per trace end, abort or C function call recorded. */
typedef void (*GmodJitEventFn)(const GmodJitEvent *e);
extern GmodJitEventFn volatile gmod_jitevent;
/* JIT coverage changes, GMOD_JC_* (gmod_set_jitcov). */
extern int gmod_jitcov;
/* Most varargs a trace passes on in its base frame (lj_record.c, rec_varg). */
#define GMOD_VARG_MAX	8
#if LJ_HASJIT
LJ_FUNC void gmod_jit_event(struct jit_State *J, int kind, int reason, int aux);
#define GMOD_JIT_EVENT(J, k, r, a) \
  do { if (gmod_jitevent) gmod_jit_event((J), (k), (r), (a)); } while (0)
#endif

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
