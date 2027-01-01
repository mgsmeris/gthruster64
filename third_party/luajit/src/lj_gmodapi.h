/*
** gthruster64: what the in-game module reads from the VM, as plain C types, so
** it can include this without LuaJIT's internal headers. See lj_gmod.h.
*/
#ifndef _LJ_GMODAPI_H
#define _LJ_GMODAPI_H

#include <stdint.h>
#include "lua.h"

#ifdef __cplusplus
extern "C" {
#endif

/* GC phases timed through gmod_gctimer. */
enum {
  GMOD_GCT_ATOMIC,	/* The whole atomic phase. */
  GMOD_GCT_REMARK,	/* Its sub-steps, in order: open upvalues, left-overs. */
  GMOD_GCT_ROOTS,	/* Running thread, current trace, GC roots. */
  GMOD_GCT_GRAYAGAIN,	/* The 2nd chance list. */
  GMOD_GCT_SEPARATE,	/* The finalizer walk over the userdata list. */
  GMOD_GCT_MMUDATA,	/* Marking what is to be finalized. */
  GMOD_GCT_CLEARWEAK,	/* Clearing weak tables. */
  GMOD_GCT_STRRESIZE,	/* String table resize (not part of atomic). */
  GMOD_GCT_STEP,	/* One incremental step (lj_gc_step): the parts below. */
  GMOD_GCT_FULLGC,	/* One full collection (lj_gc_fullgc, collectgarbage()). */
  GMOD_GCT_PROPAGATE,	/* Part of a step: marking (cycle start, gray objects). */
  GMOD_GCT_SWEEPSTR,	/* Part of a step: string table sweep. */
  GMOD_GCT_SWEEP,	/* Part of a step: object sweep (and string table resize). */
  GMOD_GCT_FINALIZE,	/* Part of a step: __gc finalizers, their Lua included. */
  GMOD_GCT__MAX
};

typedef struct GmodGcState {
  uint64_t total;		/* Bytes allocated. */
  uint32_t strnum;		/* Interned strings. */
  uint32_t strmask;		/* Chains of the string table, less one. */
  int strhalving;		/* 1 = it is being halved in parts. */
  int state;			/* GCSpause .. GCSfinalize. */
  int pause, stepmul;
  uint64_t udmoved, udback;	/* Userdata kept off the finalizer walk; put on it when their metatable gained a __gc. */
  uint32_t cycles;		/* Collection cycles finished. */
  uint64_t work;		/* Cost units of marking and sweeping so far. */
  uint64_t offwork;		/* Part of work done by gmod_gcoff_step. */
  uint32_t held;		/* Paced steps put off to a later frame. */
  uint32_t rate;		/* Cost units per allocated byte times 256, 0 = not paced. */
  uint64_t plan;		/* Bytes to allocate during this cycle. */
  uint64_t weak, weakslots;	/* Weak tables on the GC's list (after atomic), slots. */
  uint64_t weakbig[3];		/* The three largest, in slots. */
} GmodGcState;

/* A collector step that took long, and what of it was not the collector's own
** work: time the thread did not run, and memory given back to the system. */
typedef struct GmodGcSlow {
  uint64_t ticks;		/* TSC ticks from start to end. */
  uint64_t cpu;			/* Of these, the thread was running. */
  uint64_t sysfreeticks;	/* Spent giving memory back (part of ticks). */
  uint64_t sysfrees;		/* Blocks given back. */
  uint64_t heap, freed;		/* Bytes allocated before the step, freed by it. */
  int from, to;			/* Collector states before and after (GCSpause ..). */
} GmodGcSlow;

typedef struct GmodJitState {
  int on;			/* JIT enabled. */
  uint32_t alive, sizetrace;	/* Live traces, size of the trace array. */
  int hotloop, maxtrace, maxmcode;
  uint32_t flushes;		/* Full trace flushes that dropped traces. */
} GmodJitState;

/* A trace abort that raised a position's penalty (val) or blacklisted it (val 0). */
typedef struct GmodJitAbort {
  void *g;		/* global_State of the Lua state. */
  const void *pc;	/* Bytecode position (stable while its function lives). */
  const char *chunk;	/* Chunk name, valid during the call only. */
  int line, op;		/* Source line, bytecode op. */
  int reason;		/* TraceError (lj_traceerr.h). */
  int val;		/* New penalty value; 0 = blacklisted. */
  uint32_t sid;		/* Of the chunk name, as in GmodCostFrame. */
  int firstline;	/* Of the function. */
} GmodJitAbort;

/* Trace recorder events (JIT coverage), one per trace end or abort. */
enum {
  GMOD_JE_TRACE,	/* Trace compiled. reason = TraceLink, aux = start op. */
  GMOD_JE_ABORT,	/* Trace aborted. reason = TraceError, aux = 1 side trace. */
  GMOD_JE_STITCH,	/* Trace ended to stitch around a C/fast function call.
			** aux = 1: called as a metamethod (gmod_jitcov). */
  GMOD_JE_CSTOP,	/* Trace ended at a C/fast function call without stitching. */
  GMOD_JE_TYPECHECK,	/* A call to a type check of the game was recorded as its
			** result (gmod_set_typecheck). reason = the LUA_T* it
			** tests for, aux = the result. */
  GMOD_JE_MANYCALL,	/* A trace ended to stitch around the call of a function
			** at a call site with many targets (GMOD_JC_MANYCALL). */
  GMOD_JE_OBJECTCALL,	/* A call to a function that returns something of an object
			** was recorded as that (gmod_set_objectcall). reason =
			** GMOD_OC_*. */
  GMOD_JE__MAX
};
/* reason of GMOD_JE_CSTOP: why the call could not be stitched. */
enum {
  GMOD_CSTOP_MULTRES,	/* The next bytecode takes a variable number of values. */
  GMOD_CSTOP_NOTLUA,	/* Called from a metamethod or C, not a Lua call. */
  GMOD_CSTOP_SPECIAL,	/* error, debug.sethook, jit.flush. */
  GMOD_CSTOP_DEPTH0,	/* Tail-called in the trace's base frame. */
  GMOD_CSTOP__MAX
};

typedef struct GmodJitEvent {
  int kind, reason, aux;
  const char *chunk;	/* Lua function where it happened; valid during the call. */
  int line, op;		/* Source line and bytecode op there (-1 unknown). */
  int ffid;		/* Called function: fast function id (1 = plain C), -1 none. */
  const void *cfunc;	/* Its lua_CFunction, if any. */
} GmodJitEvent;

/* Hooks, null when off. Set them on the game thread, outside any Lua call. */
LUA_API void gmod_set_gctimer(void (*fn)(lua_State *L, int phase, uint64_t ticks));
/* Called after every step (lj_gc_step) of minticks or more. */
LUA_API void gmod_set_gcslow(void (*fn)(lua_State *L, const GmodGcSlow *s), uint64_t minticks);
LUA_API void gmod_set_jitabort(void (*fn)(const GmodJitAbort *a));
LUA_API void gmod_set_jitevent(void (*fn)(const GmodJitEvent *e));
/* The JIT coverage changes (lj_gmod.h, gmod_jitcov), a mask; all on by default. */
enum {
  GMOD_JC_VARG = 1,	/* Pass on varargs in a trace's base frame (lj_record.c). */
  GMOD_JC_MMSTITCH = 2,	/* Stitch around C metamethods (lj_ffrecord.c). */
  GMOD_JC_MRES = 4,	/* Stitch before *M instructions (lj_ffrecord.c). */
  GMOD_JC_MANYCALL = 8,	/* Stitch at call sites with many targets (lj_record.c). */
  GMOD_JC_ALL = 15
};
LUA_API void gmod_set_jitcov(int mask);
/* The game's type checks (isstring, isnumber, istable, isfunction, isbool) in
** compiled code: a call to one is recorded as its result (lj_ffrecord.c,
** recff_gmod_typecheck). The VM asks fn, on the thread that records a trace,
** whether the C function f called on thread L is one; non-zero says yes and
** fills tc. Such a function stores the calling thread in *state, pushes
** lua_type(L, 1) == type as seen by the interface *iface, returns 1, and has
** no other effect and no error. Null (the default): every call is made.
** Before any Lua state is made. */
typedef struct GmodTypeCheck {
  int type;		/* LUA_TBOOLEAN, _TNUMBER, _TSTRING, _TTABLE or _TFUNCTION. */
  void **iface;		/* Where the function's DLL keeps its Lua interface. */
  void *base;		/* The interface of L's state: what *iface must hold. */
  lua_State **state;	/* Where that interface keeps the thread it works on. */
} GmodTypeCheck;
typedef int (*GmodTypeCheckFn)(lua_State *L, lua_CFunction f, GmodTypeCheck *tc);
LUA_API void gmod_set_typecheck(GmodTypeCheckFn fn);
/* The game's functions on entities and vectors that do nothing a script could
** see but return a value (Entity:GetPos, Vector:DistToSqr) in compiled code: a
** call to one becomes a call to ask (lj_ffrecord.c, recff_gmod_objectcall). The
** VM asks fn as it does for type checks; the function has to do the same as one
** of those but for its answer. ask runs on the thread the trace runs on and must
** not call into Lua: the Lua stack is not in order then. "Shipped" below means
** that the function itself has to be called, which is always right; ask must not
** have changed anything a script or that call could tell. Null (the default):
** every call is made. Before any Lua state is made. */
enum {			/* GmodObjectCall.kind: what is returned; the type of ask. */
  GMOD_OC_CONST,	/* The boolean in value, whatever the arguments. No ask. */
  GMOD_OC_BOOLEAN,	/* GmodAskInt. Negative: shipped. */
  GMOD_OC_TABLE,	/* GmodAskInt: a table's registry reference. Negative: shipped. */
  GMOD_OC_INTEGER,	/* GmodAskInt. GMOD_ASK_SHIPPED: shipped. */
  GMOD_OC_STRING,	/* GmodAskString. NULL: shipped. */
  GMOD_OC_NUMBER,	/* GmodAskNumber. Never shipped. */
  GMOD_OC_STRUCT,	/* GmodAskStruct: a new structure. 0: shipped. */
  GMOD_OC_INDEX		/* __index of a structure of three floats: what its metatable
			** holds, else x, y or z by the first letter. No ask. */
};
enum {			/* GmodObjectCall.args: what ask gets for an argument. */
  GMOD_ARG_NONE,	/* NULL; the argument is not looked at. */
  GMOD_ARG_OBJECT,	/* A userdata: its memory. ask checks what it is. */
  GMOD_ARG_STRUCT,	/* A userdata of type byte structtype: its value, not NULL. */
  GMOD_ARG_NUMBER	/* A number: a pointer to the double. */
};
#define GMOD_ASK_SHIPPED	(-2147483647-1)
/* A structure as the game keeps it in a userdata: { void *value; uint8_t type; },
** and the value behind it. */
typedef struct GmodStruct {
  float value[3];
  int type;		/* The type byte. */
  int metatable;	/* Registry reference of its metatable. */
} GmodStruct;
typedef int (*GmodAskInt)(const void *a, const void *b);
typedef const char *(*GmodAskString)(const void *a, const void *b);
typedef double (*GmodAskNumber)(const void *a, const void *b);
typedef int (*GmodAskStruct)(GmodStruct *s, const void *a, const void *b);
typedef struct GmodObjectCall {
  int kind;
  int value;
  int args[2];
  int structtype;
  void (*ask)(void);	/* Cast to the type of kind. */
  void **iface;		/* These three as in GmodTypeCheck. */
  void *base;
  lua_State **state;
} GmodObjectCall;
typedef int (*GmodObjectCallFn)(lua_State *L, lua_CFunction f, GmodObjectCall *oc);
LUA_API void gmod_set_objectcall(GmodObjectCallFn fn);
/* pairs() over string keys in the stock VM's order (lj_gmod.h); on by default.
** Before any Lua state is made. */
LUA_API void gmod_set_pairsorder(int on);
/* Keeping finalizer-free userdata off the walk; on by default. */
LUA_API void gmod_set_udmove(int on);

/* Collector pacing (lj_gmod.h); off by default. ticksperms: TSC ticks per
** millisecond, for the time bounds (0 = none). Before any Lua state runs. */
LUA_API void gmod_set_gcpace(int on, double ticksperms);
/* A new frame begins: the collector's time budget starts again. Game thread. */
LUA_API void gmod_gcframe(void);

/* Marking and sweeping from a worker thread, with the pacing on (gcworker.h).
** The caller keeps the game thread out of the state while the worker has it:
**   gmod_gcoff_state     game thread: the state to work on, given by any of its
**                        threads and kept as its main thread; lua_close clears it.
**   gmod_gcoff_getstate  game thread.
**   gmod_gcoff_ready     game thread: 1 if it is outside all Lua calls, hooks,
**                        finalizers and traces, and there is work.
**   gmod_gcoff_step      worker: one small step (4096 cost units plus an object);
**                        0 = nothing left for it. It never starts a cycle, runs
**                        the atomic phase, ends a sweep or calls a finalizer,
**                        and allocates nothing. */
LUA_API void gmod_gcoff_state(lua_State *L);
LUA_API lua_State *gmod_gcoff_getstate(void);
LUA_API int gmod_gcoff_ready(lua_State *L);
LUA_API int gmod_gcoff_step(lua_State *L);

/* The main thread of the state that L, a thread or coroutine, belongs to. */
LUA_API lua_State *gmod_mainthread(lua_State *L);

/* weak: also walk the weak-table list (complete at the end of atomic). */
LUA_API void gmod_gcstate(lua_State *L, GmodGcState *s, int weak);
LUA_API void gmod_jitstate(lua_State *L, GmodJitState *s);
LUA_API void *gmod_G(lua_State *L);
/* Every userdata the finalizer walk visits, by metatable (0 = none). */
LUA_API void gmod_udata_walk(lua_State *L, void (*fn)(void *ctx, const void *mt), void *ctx);
/* Does this metatable (as passed to the walk) have a __gc key? */
LUA_API int gmod_mt_hasgc(lua_State *L, const void *mt);
LUA_API int gmod_hookflags(lua_State *L);
/* Tests: are the userdata lists as they should be? 0 = yes, else which rule broke. */
LUA_API int gmod_udata_check(lua_State *L);

/* -- Which Lua costs how much time (lj_gmodcost.c) ------------------------
**
** Game thread, except for the ring of samples asked for. Whoever asks writes
** gmod_cost_ticks[head % GMOD_COST_TICKS], then head, then ctl.pending. One at
** a time: the timer thread, or for it the game thread in a user APC.
**
** An APC ends an alertable wait early, so it may only arrive while the game
** thread runs Lua or the VM itself, never in a C function of the engine. For
** that ctl.inlua is 1 only from a call into Lua or the return of a C function
** to it until the next C function or the return to C. The timer sets
** ctl.sending to ASKING and makes that visible to all threads
** (FlushProcessWriteBuffers). From then on the game thread, each time it has
** cleared inlua, adds LEFTONCE to sending with a locked operation, which makes
** the cleared inlua visible first. The timer reads sending, then inlua, and if
** that is 1 changes sending to COMING, which fails if the thread left Lua since,
** and sends. While it is COMING the game thread waits until the APC has been.
** So none can arrive while inlua is 0, and nobody waits while the timer prepares.
*/
#define GMOD_COST_ASKING	1
#define GMOD_COST_COMING	2
#define GMOD_COST_LEFTONCE	4
#define GMOD_COST_TICKS	64
#define GMOD_COST_RETS	4
#define GMOD_COST_SCAN	192	/* Stack words searched for a return address into machine code. */
#define GMOD_COST_ALLOC	0x20000	/* About one sample per so many bytes allocated. */
#define GMOD_COST_COUNTED 4096	/* Slots for C functions whose calls are counted. */

/* GmodCostTick.pc when the thread is in a C function or about to leave Lua code.
** For the latter the time is taken for machine code if the function has some.
*/
#define GMOD_COST_LEFT	1

typedef struct GmodCostTick {
  uint64_t time;	/* TSC when it was taken. */
  uint64_t weight;	/* TSC ticks it stands for. */
  uintptr_t pc;
  uintptr_t ret[GMOD_COST_RETS];  /* Words of the stack within mclo .. mchi, innermost first. */
} GmodCostTick;
extern GmodCostTick gmod_cost_ticks[GMOD_COST_TICKS];
extern volatile uint32_t gmod_cost_head;
typedef struct GmodCostCtl {	/* vm_x64.dasc knows the offsets. */
  volatile uint32_t pending;	/* A sample was asked for. */
  volatile uint32_t sending;
  volatile uint32_t inlua;
  uint32_t unused;
  lua_CFunction counted[GMOD_COST_COUNTED];
} GmodCostCtl;
extern GmodCostCtl gmod_cost_ctl;
extern volatile uintptr_t gmod_cost_mclo, gmod_cost_mchi;  /* All machine code of all states. */

/* A function on the stack. The pointers are valid during the callback. */
typedef struct GmodCostFrame {
  const void *id;	/* Lua function: its prototype. C function: its address. */
  const void *func;	/* C function: its closure, else NULL. */
  const char *chunk;	/* Chunk name; a string's sid is unique in its state. */
  uint32_t chunklen, sid;
  int32_t line;		/* First line. */
  const char *arg;	/* First argument when it is a string. */
  uint32_t arglen, argsid;
  const void *base;	/* Its slots, NULL when it is inlined in a trace. */
  lua_State *L;
  ptrdiff_t slot;	/* Place of the function in L's stack. */
} GmodCostFrame;

typedef struct GmodCostSample {
  lua_State *L;
  void *g;
  const GmodCostFrame *frames;	/* Running function first. */
  int nframes;
  int compiled;		/* It ran as machine code. */
  uint64_t ticks;	/* TSC ticks the sample stands for. */
  uint64_t bytes;	/* Allocated bytes it stands for. */
} GmodCostSample;

enum { GMOD_COST_GC, GMOD_COST_JIT };	/* span: collector, trace compiler. */

typedef struct GmodCostHooks {
  void (*sample)(const GmodCostSample *s);
  void (*span)(void *g, int what, uint64_t ticks, int done);  /* done: a cycle or a trace ended. */
  int (*ccall)(void *g, lua_CFunction f, uint64_t ticks);  /* 0: stop counting this function. */
  void (*closed)(void *g);  /* The state is going away. */
  void (*aborted)(const struct GmodJitAbort *a);  /* As gmod_jitabort. */
  void (*ended)(uint32_t head);	/* See gmod_cost_pcall. head: gmod_cost_head at its start. */
} GmodCostHooks;

/* What lua_pcall is about to call. */
typedef struct GmodCostCall {
  GmodCostFrame fn;	/* id is NULL when it is no function. */
  uint32_t keysid;	/* sid of the name it was fetched by, or 0. */
} GmodCostCall;

/* The same in short, for calls whose row is known already. */
typedef struct GmodCostId {
  uint32_t sid;		/* Chunk of a Lua function; 0 for C functions. */
  int32_t line;
  const void *cfunc;	/* C function's address, else NULL. */
  uint32_t event;	/* sid of the first argument when it is a string and the second a table. */
  int32_t udtype;	/* GMod's type number when the first argument is userdata, or -1. */
  ptrdiff_t slot;	/* Place of the function in L's stack. */
} GmodCostId;

/* What the engine calls again and again: a function with an argument that says
** what for. Found by addresses, so whoever keeps these clears them now and then.
*/
typedef struct GmodCostSite {
  uint64_t fn, arg;	/* The function's value; what its first argument is. */
  const void *pc;	/* Of its prototype or C function. */
  int32_t line;
  /* The rest belongs to the caller of gmod_cost_site. */
  uint32_t row, usual, calls, eventsid;
  uint32_t sid;		/* Of the source, 0 for a C function; from gmod_cost_siteset. */
  void *timing;
  uint32_t listed, unused;	/* One cache line in all. */
} GmodCostSite;
#define GMOD_COST_SITES	1024
typedef struct GmodCostFast {
  GmodCostSite *cur;	/* The call that goes on; NULL when none or when the caller took it over. */
  ptrdiff_t slot;	/* As GmodCostId.slot. */
  uint32_t untiltimed;	/* The call that makes it 0 is to be timed: not done here. */
  uint32_t nlisted;
  uint32_t listed[GMOD_COST_SITES];	/* Sites with calls. */
} GmodCostFast;
extern GmodCostSite gmod_cost_sites[GMOD_COST_SITES];
extern GmodCostFast gmod_cost_fast;
/* The site for the call, or the place where it could be (hit = 0). */
LUA_API GmodCostSite *gmod_cost_site(lua_State *L, int nargs, int *hit);
LUA_API void gmod_cost_siteset(GmodCostSite *s, lua_State *L, int nargs);
/* lua_pcall for a call of the engine that is at a known site: only counted.
** -1: not such a call, nothing is done. When a sample was taken, or the caller
** took the call over, hooks.ended is called after it.
*/
LUA_API int gmod_cost_pcall(lua_State *L, int nargs, int nresults, int errfunc);

typedef void (*GmodCostNameFn)(void *ctx, const char *lib, const char *name, lua_CFunction f);

LUA_API void gmod_cost_start(const GmodCostHooks *h);
LUA_API void gmod_cost_stop(void);
LUA_API void gmod_cost_ask(void);	/* After a tick was noted, on the game thread or while it is suspended. */
LUA_API uint64_t gmod_cost_take(void);	/* The ticks no poll has taken. */
LUA_API int gmod_cost_attach(lua_State *L);	/* 0: too many states. */
LUA_API uint32_t gmod_cost_sid(const char *name, size_t len);	/* As GmodCostCall.keysid. */
LUA_API void *gmod_cost_state(lua_State *L);	/* What a sample gives as g. */
LUA_API void gmod_cost_call(lua_State *L, int nargs, GmodCostCall *c);
LUA_API int gmod_cost_callid(lua_State *L, int nargs, GmodCostId *id);	/* 0: no function. */
extern lua_State *gmod_cost_entry;	/* The thread of the engine's innermost call. */
LUA_API uint64_t gmod_cost_allocated(void);	/* Bytes asked for by the recorded states. */
/* In place of the API functions while recording: they note names of functions. */
LUA_API void gmod_cost_gettable(lua_State *L, int idx);
LUA_API void gmod_cost_getfield(lua_State *L, int idx, const char *k);
LUA_API void gmod_cost_rawget(lua_State *L, int idx);
LUA_API int gmod_cost_slot(const GmodCostFrame *f, int slot, GmodCostFrame *out);
LUA_API int gmod_cost_count(lua_CFunction f);  /* Count this C function's calls. */
LUA_API int gmod_cost_global(lua_State *L, const char *lib, const char *name, GmodCostFrame *f);
LUA_API void gmod_cost_names(lua_State *L, GmodCostNameFn fn, void *ctx);

#ifdef __cplusplus
}
#endif

#endif
