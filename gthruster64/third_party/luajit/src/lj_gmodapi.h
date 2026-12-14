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
  GMOD_GCT__MAX
};

typedef struct GmodGcState {
  uint64_t total;		/* Bytes allocated. */
  uint32_t strnum;		/* Interned strings. */
  int state;			/* GCSpause .. GCSfinalize. */
  int pause, stepmul;
  uint64_t udmoved, udback;	/* Userdata moved off the finalizer walk, and back. */
  uint64_t weak, weakslots;	/* Weak tables on the GC's list (after atomic), slots. */
  uint64_t weakbig[3];		/* The three largest, in slots. */
} GmodGcState;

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
} GmodJitAbort;

/* Hooks, null when off. Set them on the game thread, outside any Lua call. */
LUA_API void gmod_set_gctimer(void (*fn)(lua_State *L, int phase, uint64_t ticks));
LUA_API void gmod_set_jitabort(void (*fn)(const GmodJitAbort *a));
/* Moving finalizer-free userdata off the walk; on by default. */
LUA_API void gmod_set_udmove(int on);

/* weak: also walk the weak-table list (complete at the end of atomic). */
LUA_API void gmod_gcstate(lua_State *L, GmodGcState *s, int weak);
LUA_API void gmod_jitstate(lua_State *L, GmodJitState *s);
LUA_API void *gmod_G(lua_State *L);
/* Every userdata the finalizer walk visits, by metatable (0 = none). */
LUA_API void gmod_udata_walk(lua_State *L, void (*fn)(void *ctx, const void *mt), void *ctx);
/* Does this metatable (as passed to the walk) have a __gc key? */
LUA_API int gmod_mt_hasgc(lua_State *L, const void *mt);
LUA_API int gmod_hookflags(lua_State *L);

#ifdef __cplusplus
}
#endif

#endif
