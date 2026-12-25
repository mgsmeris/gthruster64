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
  GMOD_JC_ALL = 7
};
LUA_API void gmod_set_jitcov(int mask);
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
**   gmod_gcoff_state     game thread: the state to work on; lua_close clears it.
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
** Game thread, except for the ring of samples asked for: a timer thread
** suspends the game thread, writes gmod_cost_ticks[head % GMOD_COST_TICKS],
** then head, then pending, and resumes it.
*/
#define GMOD_COST_TICKS	64
#define GMOD_COST_RETS	4
#define GMOD_COST_SCAN	192	/* Stack words searched for a return address into machine code. */
#define GMOD_COST_ALLOC	0x20000	/* About one sample per so many bytes allocated. */
#define GMOD_COST_KEY	48

typedef struct GmodCostTick {
  uint64_t time;	/* TSC when it was taken. */
  uint64_t weight;	/* TSC ticks it stands for. */
  uintptr_t pc;
  uintptr_t ret[GMOD_COST_RETS];  /* Words of the stack within mclo .. mchi, innermost first. */
} GmodCostTick;
extern GmodCostTick gmod_cost_ticks[GMOD_COST_TICKS];
extern volatile uint32_t gmod_cost_head, gmod_cost_pending;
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
} GmodCostHooks;

/* What lua_pcall is about to call. */
typedef struct GmodCostCall {
  GmodCostFrame fn;	/* id is NULL when it is no function. */
  ptrdiff_t slot;
  char key[GMOD_COST_KEY];  /* The name it was last fetched by, or "". */
  int udtype;		/* GMod's type number when the first argument is userdata, or -1. */
  int arg2table;
} GmodCostCall;

typedef void (*GmodCostNameFn)(void *ctx, const char *lib, const char *name, lua_CFunction f);

LUA_API void gmod_cost_start(const GmodCostHooks *h);
LUA_API void gmod_cost_stop(void);
LUA_API int gmod_cost_attach(lua_State *L);	/* 0: too many states. */
LUA_API void *gmod_cost_state(lua_State *L);	/* What a sample gives as g. */
LUA_API void gmod_cost_call(lua_State *L, int nargs, GmodCostCall *c);
LUA_API void gmod_cost_setentry(lua_State *L);	/* The thread of the call that goes on. */
LUA_API int gmod_cost_slot(const GmodCostFrame *f, int slot, GmodCostFrame *out);
LUA_API int gmod_cost_count(lua_State *L, const void *func);  /* Count this C function's calls. */
LUA_API int gmod_cost_global(lua_State *L, const char *lib, const char *name, GmodCostFrame *f);
LUA_API void gmod_cost_names(lua_State *L, GmodCostNameFn fn, void *ctx);

#ifdef __cplusplus
}
#endif

#endif
