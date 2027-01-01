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
#include "luaconf.h"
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

/* -- Addresses a script can read -------------------------------------------
** GMod ORs this into every address that tostring, string.format("%p") and
** lua_topointer give (stock 29940, lj_obj_ptr) and into the " at %p" of a
** traceback (stock 1BA07). A script learns which objects differ, not where they
** are, and such a string is always "0x" and 16 digits. A value that is no
** object gives the mask itself.
*/
#define GMOD_PTRMASK		U64x(80880822,80880822)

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
** between cycles, so that walk is the GC's longest pause. Userdata are kept on
** two lists instead: the walk behind the main thread, for those that may need a
** finalizer, and g->gmod_udplain for the rest, which only the sweep visits.
**
** A userdata starts on the plain list (no metatable, no finalizer). Each
** lua_setmetatable decides where it belongs, in O(1), since the links are kept
** both ways (GCudata.gmod_pprev). It goes on the walk if
**   - the metatable has a __gc key, or
**   - the metatable is new: fewer than GMOD_MT_SETTLED userdata got it so far.
**     newproxy(true) makes a metatable per userdata and gives it a __gc next.
** Otherwise the metatable is watched (GMOD_GC_WATCHMT): should it get a __gc key
** after all, the plain list is searched once, before the next walk. (Until
** December 2026 moved userdata went to the list of all objects, and every such
** search went over the whole heap: 58 ms in game.)
**
** Finalizers run in reverse order of creation within a cycle, as Lua defines it.
** Each userdata has a creation number; when one goes on the walk out of order,
** the walk's list is sorted before it is used.
*/
#define GMOD_GC_WATCHMT		0x80	/* GCtab.marked: plain userdata use it. */
#define GMOD_MT_SETTLED		8

LJ_FUNC void gmod_udata_new(global_State *g, GCudata *ud);
LJ_FUNC void gmod_udata_setmt(lua_State *L, GCudata *ud);
LJ_FUNC void gmod_udata_plain(global_State *g, GCudata *ud);
LJ_FUNC void gmod_udata_beforewalk(global_State *g);

static LJ_AINLINE int gmod_hasgckey(global_State *g, GCtab *mt)
{
  return mt && lj_tab_getstr(mt, mmname_str(g, MM_gc)) != NULL;
}

/* -- The order of pairs() ----------------------------------------------------
** Where a string key goes in a table is decided by GCstr.sid. Current LuaJIT 2.1
** numbers strings as they are made, from a random start that changes every few
** strings, so pairs() gives another order in every game start. In beta3, which
** GMod ships, it was the string's hash, without a seed: the same order for the
** same insertions, always and on every computer. Addons can depend on that
** without knowing it. With gmod_pairsorder the ID is that hash, and tables are
** laid out as in the stock VM (vmdiff compares them).
** The hash reads at most 16 bytes of a string, so in beta3 all keys that differ
** only elsewhere share one chain in a table: with 2000 model paths that differ
** in a number before ".mdl", a lookup takes 1 us. So only the first strings with
** the same hash get it as their ID (GMOD_SID_SAME of them at a time); the others
** get a hash of the whole string. Tables with many such keys do not have the
** stock order, and theirs can depend on the order the strings were made in.
** Interning: chains that get long switch to the dense hash with its random seed,
** whatever the sparse hash does, so a fixed one does not weaken that.
*/
#define GMOD_SID_SAME		8
extern int gmod_pairsorder;

/* -- Collector pacing --------------------------------------------------------
** LuaJIT waits until the heap has doubled, then does 2 cost units of work per
** allocated byte until the cycle is over: many frames without any collector work,
** then a stretch of frames with all of it. With pacing on and the pause and step
** multiplier at their defaults (200, 200):
**   - A cycle starts when the stock rule starts it, so there are as many cycles.
**   - Marking goes at the stock rate. What a program changes while marking goes
**     on is marked again in the atomic phase, which cannot be split, so a longer
**     mark phase would make that one longer.
**   - The sweep is spread over half of what can be allocated until the next cycle:
**     rate = sweep work of the last cycle / (live heap/2), at most stock. (Over
**     3/4 the freed memory came back too late for a program that fills and drops
**     its heap in turns: 12% more collector time, against 6%.)
**   - A step takes 1/4 ms at most (plus one object), and a frame has a budget:
**     0.3 ms, or twice the collector's usual need if that is more. What is due
**     beyond it waits for the next frames. The budget grows when the work is
**     behind its plan and ends when the phase has used twice the bytes planned.
**     A frame over 16 ms gets 1/16 of the time beyond that on top, more when the
**     work is behind its plan; so does code that runs without frames (loading).
**     (Until December 2026 such a frame had no limit, and a script that ran long
**     and allocated all the time paid for much of the sweep: 33 of 136 ms.)
**   - Freeing counts by size as well: a block of 128 KB or more goes back to the
**     system at once, which takes far longer than freeing a small object.
**     That bounds the heap: over the stock peak by at most the bytes planned for
**     the phase that is late (marking: half the marked bytes; sweep: half the live heap).
** A state whose pause or step multiplier was changed (collectgarbage) is run by
** the stock rule, and collectgarbage("step") does exactly the stock steps.
*/
#define GMOD_PACE_INTERVAL	4096u	/* Bytes between two steps. */
#define GMOD_PACE_MINPLAN	65536u
#define GMOD_PACE_FREE		262144u	/* Bytes freed between two looks at the clock. */
#define GMOD_PACE_STOCK		(LUAI_GCMUL*256/100)	/* The stock rate. */

extern int gmod_gcpace;
extern lua_State *gmod_gcoff_L;
#define gmod_pace_on(g) \
  (gmod_gcpace && (g)->gmod_gccycles && (g)->gc.pause == LUAI_GCPAUSE && \
   (g)->gc.stepmul == LUAI_GCMUL)
/* Phase changes, in either mode, so there is always a last cycle to go by. */
LJ_FUNC void gmod_pace_atomic(global_State *g);	/* Marking done. */
LJ_FUNC void gmod_pace_cycle(global_State *g);	/* Sweep and finalizers done. */
LJ_FUNC void gmod_pace_restart(global_State *g);
LJ_FUNC int gmod_pace_begin(global_State *g);	/* 0 = put off. */
LJ_FUNC int gmod_pace_timeup(global_State *g);
LJ_FUNC void gmod_pace_end(global_State *g, int cycleend);
LJ_FUNC int gmod_pace_due(global_State *g);	/* Would a step do work now? */
LJ_FUNC int gmod_gc_stepapi(lua_State *L);	/* lj_gc.c */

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
/* Which C functions are type checks of the game (gmod_set_typecheck). */
extern GmodTypeCheckFn gmod_typecheck;
/* Which C functions only return something of an object (gmod_set_objectcall),
** and the calls compiled code asks them with. */
extern GmodObjectCallFn gmod_objectcall;
/* The game's userdata block: { void *value; uint8_t type; }, a new structure's
** value behind it. */
#define GMOD_BLOCK_TYPE		8
#define GMOD_BLOCK_STRUCT	16
#define GMOD_BLOCK_SIZE		32
LJ_FUNC int32_t lj_gmod_objint(const void *a, const void *b, void *ask);
LJ_FUNC GCtab *lj_gmod_objtab(lua_State *L, const void *a, const void *b, void *ask);
LJ_FUNC GCstr *lj_gmod_objstr(lua_State *L, const void *a, const void *b, void *ask);
LJ_FUNC double lj_gmod_objnum(const void *a, const void *b, void *ask);
LJ_FUNC GCudata *lj_gmod_objnew(lua_State *L, const void *a, const void *b, void *ask,
				GCfunc *fn);
/* Most varargs a trace passes on in its base frame (lj_record.c, rec_varg). */
#define GMOD_VARG_MAX	8
/* Targets of a call site inlined in one tree of traces, at most (lj_record.c). */
#define GMOD_CALL_TARGETS	16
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
/* Long steps: set together, before the timer. */
typedef void (*GmodGcSlowFn)(lua_State *L, const GmodGcSlow *s);
extern GmodGcSlowFn volatile gmod_gcslow;
extern uint64_t gmod_gcslowticks;
LJ_FUNC uint64_t gmod_cputicks(void);	/* The thread's running time, in TSC ticks. */
static LJ_AINLINE void gmod_gctime(lua_State *L, int phase, uint64_t ticks)
{
  GmodGcTimer fn = gmod_gctimer;
  if (fn) fn(L, phase, ticks);
}
/* Start a timer v; GMOD_TLAP reports the time since then (or the last lap). */
#define GMOD_TSTART(v)	uint64_t v = gmod_gctimer ? gmod_ticks() : 0
#define GMOD_TLAP(v, phase) \
  if (v) { uint64_t t_ = gmod_ticks(); gmod_gctime(L, (phase), t_ - v); v = t_; }

/* -- Which Lua costs how much time (lj_gmodcost.c) ------------------------ */

/* Where the interpreter polls when a sample is due. ENTER: a function was called,
** the time was its caller's. LEAVE: the function at base is about to return,
** call on or enter machine code, or it is a C function that has returned.
** WAIT: only until the user APC on its way has arrived. Must match vm_x64.dasc.
*/
#define GMOD_COST_ENTER	0
#define GMOD_COST_LEAVE	1
#define GMOD_COST_WAIT	2
struct GCtrace;
extern int gmod_cost_on;
LJ_FUNCA void gmod_cost_poll(lua_State *L, TValue *base, uint32_t site);
LJ_FUNCA int gmod_cost_ccall(lua_State *L, lua_CFunction f);
LJ_FUNC void gmod_cost_overlay(global_State *g, int plain);
LJ_FUNC void gmod_cost_unlay(global_State *g);
LJ_FUNC void *gmod_cost_allocf(void *ud, void *p, size_t osz, size_t nsz);
LJ_FUNC lua_Alloc gmod_cost_ownalloc(global_State *g);
LJ_FUNC void gmod_cost_setalloc(global_State *g, lua_Alloc f, void *ud);
LJ_FUNC void gmod_cost_tracenew(global_State *g, const struct GCtrace *T);
LJ_FUNC void gmod_cost_tracefree(global_State *g, const struct GCtrace *T);
LJ_FUNC void gmod_cost_flush(global_State *g);
LJ_FUNC void gmod_cost_close(global_State *g);
LJ_FUNC void gmod_cost_abort(const GmodJitAbort *a);
LJ_FUNC uint64_t gmod_cost_begin(void);
LJ_FUNC void gmod_cost_end(lua_State *L, int what, uint64_t t0, int done);
/* lua_getfield; returns the sid of the name. */
LJ_FUNC uint32_t gmod_getfield(lua_State *L, int idx, const char *k);
/* Lua gave the thread back to the C code that called it. */
#define GMOD_COST_INC() \
  ((void)(LJ_UNLIKELY(gmod_cost_ctl.inlua) && (gmod_cost_leavelua(), 0)))
LJ_FUNC void gmod_cost_leavelua(void);
/* C code calls Lua. poll: L's topmost frame is that of the C function. */
#define GMOD_COST_LUA(L, poll) \
  ((void)(LJ_UNLIKELY(gmod_cost_on) && (gmod_cost_enterlua((L), (poll)), 0)))
LJ_FUNC void gmod_cost_enterlua(lua_State *L, int poll);
/* For gmod_cost_pcall (lj_api.c). */
/* Recorded, and the C function target is laid: neither hooks nor a trace being recorded. */
#define gmod_cost_laid(g)	((g)->gmod_cost && !((g)->dispatchmode & ~0x10))  /* DISPMODE_JIT. */
LJ_FUNC void gmod_cost_callended(uint32_t head);
/* What the engine calls the function for: an event by its string's number, or
** the type of a GMod object.
*/
static LJ_AINLINE uint64_t gmod_cost_sitearg(cTValue *o, int nargs)
{
  if (nargs > 0) {
    if (tvisstr(o+1)) {
      if (nargs > 1 && tvistab(o+2)) return strV(o+1)->sid | (uint64_t)1 << 40;
    } else if (tvisudata(o+1) && udataV(o+1)->len >= sizeof(void *)+1) {
      return ((const uint8_t *)uddata(udataV(o+1)))[sizeof(void *)] | (uint64_t)2 << 40;
    }
  }
  return 0;
}
static LJ_AINLINE int32_t gmod_cost_siteline(const GCfunc *fn)
{
  return isluafunc(fn) ? (int32_t)funcproto(fn)->firstline : 0;
}
static LJ_AINLINE int gmod_cost_issite(const GmodCostSite *s, cTValue *o, uint64_t arg)
{
  return s->fn == o->u64 && s->arg == arg && s->pc == mref(funcV(o)->c.pc, void) &&
	 s->line == gmod_cost_siteline(funcV(o));
}
/* Two places for each; a new one takes the emptier. */
static LJ_AINLINE GmodCostSite *gmod_cost_findsite(cTValue *o, int nargs, int *hit)
{
  uint64_t arg = gmod_cost_sitearg(o, nargs);
  uint32_t i = (uint32_t)((((o->u64 >> 4) ^ arg) * U64x(9E3779B9,7F4A7C15)) >> 54);
  GmodCostSite *s = &gmod_cost_sites[i], *t = &gmod_cost_sites[i^1];
  *hit = 1;
  if (LJ_LIKELY(gmod_cost_issite(s, o, arg))) return s;
  if (gmod_cost_issite(t, o, arg)) return t;
  *hit = 0;
  return s->fn && (!t->fn || t->calls < s->calls) ? t : s;
}
/* The VM's own allocator, also while gmod_cost_allocf stands before it. */
#define gmod_ownalloc(g) \
  ((g)->allocf == lj_alloc_f || \
   ((g)->gmod_cost && gmod_cost_ownalloc((g)) == lj_alloc_f))

#endif
#endif
