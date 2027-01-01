/*
** gthruster64: API functions only GMod's lua_shared.dll has. See lj_gmod.h.
*/
#define lj_gmod_c
#define LUA_CORE

#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lj_obj.h"
#include "lj_gmod.h"
#include "lj_gc.h"
#include "lj_str.h"
#include "lj_tab.h"
#include "lj_jit.h"
#include "lj_udata.h"
#include "lj_dispatch.h"

#include "lj_alloc.h"

#if defined(_MSC_VER)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#endif

#if LUAJIT_GMOD

/* lua_typename with GMod's third argument (stock 19A40, 14460): a userdata
** with a stack index is named by its metatable's MetaName, else "UserData". */
LUA_API const char *gmod_lua_typename(lua_State *L, int t, int idx)
{
  static char name[0x80];
  if (t == LUA_TUSERDATA && idx != 0) {
    if (lua_getmetatable(L, idx)) {
      lua_pushstring(L, "MetaName");
      lua_gettable(L, -2);
      if (lua_isstring(L, -1)) {
	strncpy(name, lua_tolstring(L, -1, NULL), sizeof(name));
	name[sizeof(name)-1] = '\0';
	lua_settop(L, -3);
	return name;
      }
      lua_settop(L, -3);
    }
    return "UserData";
  }
  return lua_typename(L, t);
}

/* luaL_newmetatable_type (stock 178E0): luaL_newmetatable that stores this
** MetaID. The ID passes through a process-wide value, as in the original. */
int gmod_metaid;

/* Hook and finalizer flags (HOOK_ACTIVE, HOOK_GC) of the state's VM, for code that must
** not run Lua work inside a hook or a __gc call. */
LUA_API int gmod_hookflags(lua_State *L)
{
  return G(L)->hookmask & (HOOK_ACTIVE|HOOK_GC);
}

LUALIB_API int luaL_newmetatable_type(lua_State *L, const char *tname, int type)
{
  int r;
  gmod_metaid = type;
  r = luaL_newmetatable(L, tname);
  gmod_metaid = 0;
  return r;
}

/* lua_resume_real (stock 19120): GMod's name for lua_resume. */
LUA_API int lua_resume_real(lua_State *L, int nargs)
{
  return lua_resume(L, nargs);
}

int gmod_pairsorder = 1;

LUA_API void gmod_set_pairsorder(int on)
{
  gmod_pairsorder = on;
}

/* -- Userdata off the finalizer walk (lj_gmod.h) --------------------------- */

static int gmod_udmove = 1;

LUA_API void gmod_set_udmove(int on)
{
  gmod_udmove = on;
}

#define ud_seq(ud)	(((uint64_t)(ud)->gmod_seqhi << 32) | (ud)->gmod_seqlo)

/* Link a userdata in at *p, or take it off its list. The sweep's cursor may be
** the link inside the userdata: it then stays at the same place on that list. */
static void ud_link(GCRef *p, GCudata *ud)
{
  GCobj *next = gcref(*p);
  setgcrefr(ud->nextgc, *p);
  if (next) setmref(gco2ud(next)->gmod_pprev, &ud->nextgc);
  setgcref(*p, obj2gco(ud));
  setmref(ud->gmod_pprev, p);
}

static void ud_unlink(global_State *g, GCudata *ud)
{
  GCRef *p = mref(ud->gmod_pprev, GCRef);
  GCobj *next = gcref(ud->nextgc);
  lj_assertG(gcref(*p) == obj2gco(ud), "broken userdata chain");
  setgcrefr(*p, ud->nextgc);
  if (next) setmref(gco2ud(next)->gmod_pprev, p);
  if (mref(g->gc.sweep, GCRef) == &ud->nextgc) setmref(g->gc.sweep, p);
}

/* On the walk's list, keeping track of its order (newest first). */
static void ud_towalk(global_State *g, GCudata *ud)
{
  GCRef *p = &mainthread(g)->nextgc;
  GCobj *first = gcref(*p);
  if (first && ud_seq(gco2ud(first)) > ud_seq(ud)) g->gmod_udunsorted = 1;
  ud_link(p, ud);
  ud->unused2 = 0;
}

/* A new userdata (no metatable yet). */
void gmod_udata_new(global_State *g, GCudata *ud)
{
  uint64_t seq = ++g->gmod_udseq;
  ud->gmod_seqlo = (uint32_t)seq;
  ud->gmod_seqhi = (uint32_t)(seq >> 32);
  if (gmod_udmove) gmod_udata_plain(g, ud);
  else ud_towalk(g, ud);
}

/* A userdata on no list that needs no finalizer (any more). */
void gmod_udata_plain(global_State *g, GCudata *ud)
{
  ud_link(&g->gmod_udplain, ud);
  ud->unused2 = 1;
}

/* After lua_setmetatable on a userdata. */
void gmod_udata_setmt(lua_State *L, GCudata *ud)
{
  global_State *g = G(L);
  GCtab *mt = tabref(ud->metatable);
  int walk = 0;
  /* Finalized, or about to be (then it is on the mmudata list): never again. */
  if (ud->marked & LJ_GC_FINALIZED) return;
  if (mt) {
    if (gmod_hasgckey(g, mt)) {
      walk = 1;
    } else if (!(mt->marked & GMOD_GC_WATCHMT)) {
      if (++mt->gmod_uses < GMOD_MT_SETTLED) walk = 1;
      else mt->marked |= GMOD_GC_WATCHMT;
    }
  }
  if (walk == !ud->unused2 || (!walk && !gmod_udmove)) {
    if (!walk && ud->unused2) g->gmod_udmoved++;
    return;  /* On the right list already. */
  }
  ud_unlink(g, ud);
  /* The sweep may have been past the one place and not the other: do what it
  ** does to a live object (it is live, the caller holds it). */
  if (g->gc.state == GCSsweep) makewhite(g, obj2gco(ud));
  if (walk) {
    ud_towalk(g, ud);
  } else {
    gmod_udata_plain(g, ud);
    g->gmod_udmoved++;
  }
}

/* Merge two lists of userdata, each newest first. */
static GCobj *ud_merge(GCobj *a, GCobj *b)
{
  GCRef head;
  GCRef *p = &head;
  while (a && b) {
    GCobj **n = ud_seq(gco2ud(a)) > ud_seq(gco2ud(b)) ? &a : &b;
    setgcref(*p, *n);
    p = &(*n)->gch.nextgc;
    *n = gcref(*p);
  }
  if (a) setgcref(*p, a); else if (b) setgcref(*p, b); else setgcrefnull(*p);
  return gcref(head);
}

/* Sort the walk's list newest first: a merge sort over the runs that are in
** order already, so a few userdata out of place cost one pass. */
static void ud_sort(global_State *g)
{
  GCobj *bin[64];
  GCobj *o = gcref(mainthread(g)->nextgc), *all = NULL;
  GCRef *p;
  int i, n = 0;
  while (o) {
    GCobj *run = o, *next;
    while ((next = gcref(o->gch.nextgc)) != NULL &&
	   ud_seq(gco2ud(next)) < ud_seq(gco2ud(o)))
      o = next;
    setgcrefnull(o->gch.nextgc);
    for (i = 0; i < n && bin[i]; i++) {
      run = ud_merge(bin[i], run);
      bin[i] = NULL;
    }
    if (i == n) n++;
    bin[i] = run;
    o = next;
  }
  for (i = 0; i < n; i++)
    all = ud_merge(bin[i], all);
  p = &mainthread(g)->nextgc;
  if (all) setgcref(*p, all); else setgcrefnull(*p);
  for (; (o = gcref(*p)) != NULL; p = &o->gch.nextgc)
    setmref(gco2ud(o)->gmod_pprev, p);
  g->gmod_udunsorted = 0;
}

/* Before the finalizer walk: a watched metatable got a __gc key, so userdata on
** the plain list may need a finalizer now; and the walk's order. */
void gmod_udata_beforewalk(global_State *g)
{
  if (g->gmod_udrecheck) {
    GCRef *to = &mainthread(g)->nextgc;
    GCobj *o = gcref(g->gmod_udplain);
    g->gmod_udrecheck = 0;
    while (o) {
      GCudata *ud = gco2ud(o);
      o = gcref(o->gch.nextgc);
      if (!(ud->marked & LJ_GC_FINALIZED) &&
	  gmod_hasgckey(g, tabref(ud->metatable))) {
	ud_unlink(g, ud);
	ud_link(to, ud);
	ud->unused2 = 0;
	to = &ud->nextgc;  /* Keeps their order, so the sort has little to do. */
	g->gmod_udunsorted = 1;
	g->gmod_udback++;
      }
    }
  }
  if (g->gmod_udunsorted)
    ud_sort(g);
  if (g->gc.state == GCSsweep) {  /* From lua_close: the lists have changed. */
    setmref(g->gc.sweep, &g->gc.root);
    g->gmod_swplain = 0;
  }
}

LUA_API int gmod_udata_check(lua_State *L)
{
  global_State *g = G(L);
  GCRef *p = &mainthread(g)->nextgc;
  GCobj *o;
  uint64_t last = ~(uint64_t)0;
  for (; (o = gcref(*p)) != NULL; p = &o->gch.nextgc) {
    GCudata *ud = gco2ud(o);
    if (o->gch.gct != ~LJ_TUDATA || ud->unused2) return 1;
    if (mref(ud->gmod_pprev, GCRef) != p) return 2;
    if (ud_seq(ud) >= last && !g->gmod_udunsorted) return 3;
    last = ud_seq(ud);
  }
  for (p = &g->gmod_udplain; (o = gcref(*p)) != NULL; p = &o->gch.nextgc) {
    GCudata *ud = gco2ud(o);
    GCtab *mt = tabref(ud->metatable);
    if (o->gch.gct != ~LJ_TUDATA || !ud->unused2) return 4;
    if (mref(ud->gmod_pprev, GCRef) != p) return 5;
    /* A dead one's metatable may have been freed by the same sweep. */
    if ((ud->marked & LJ_GC_FINALIZED) || isdead(g, o) || !mt) continue;
    if (!(mt->marked & GMOD_GC_WATCHMT)) return 6;
    if (gmod_hasgckey(g, mt) && !g->gmod_udrecheck) return 7;
  }
  return 0;
}

LUA_API void gmod_udata_walk(lua_State *L, void (*fn)(void *ctx, const void *mt), void *ctx)
{
  GCobj *o = gcref(mainthread(G(L))->nextgc);
  for (; o; o = gcref(o->gch.nextgc))
    fn(ctx, o->gch.gct == ~LJ_TUDATA ? (const void *)tabref(gco2ud(o)->metatable) : NULL);
}

LUA_API int gmod_mt_hasgc(lua_State *L, const void *mt)
{
  return gmod_hasgckey(G(L), (GCtab *)mt);
}

/* -- Collector pacing (lj_gmod.h) ------------------------------------------ */

int gmod_gcpace = 0;

/* The time budget is shared by all states of the game thread. */
static struct {
  double perms;		/* TSC ticks per ms, 0 = no time bounds. */
  uint64_t start;	/* When the current frame began. */
  uint64_t used;	/* Ticks of paced steps since then. */
  uint64_t step;	/* When the current step began. */
  double average;	/* Ticks per frame, smoothed. */
} pace;

LUA_API void gmod_set_gcpace(int on, double ticksperms)
{
  gmod_gcpace = on;
  if (!on) while (lj_alloc_return_part()) ;
  memset(&pace, 0, sizeof(pace));
  pace.perms = ticksperms;
}

LUA_API void gmod_gcframe(void)
{
  /* What one long frame took is not the usual need: it counts as a little more
  ** than the average at most, which still doubles in 15 frames of real need. */
  double used = (double)pace.used, most = 2*pace.average + 0.3*pace.perms;
  if (used > most) used = most;
  pace.average += (used - pace.average) * 0.05;
  pace.start = gmod_ticks();
  /* About 0.1 ms, off this frame's budget. */
  pace.used = lj_alloc_return_part() ? gmod_ticks() - pace.start : 0;
}

/* Is this frame's budget used up (lj_gmod.h)? */
static int pace_overbudget(global_State *g)
{
  double budget = 0.3, share = 1.0/16, frame;
  if (pace.perms == 0 || g->gmod_gcused >= 2*g->gmod_gcplan) return 0;
  if (g->gmod_gcused > g->gmod_gcplan + g->gmod_gcplan/2) { budget = 2; share = 1.0/4; }
  else if (g->gmod_gcused > g->gmod_gcplan ||
	   g->gmod_gcowed > (int64_t)(g->gmod_gcplan*g->gmod_gcrate/512)) { budget = 1; share = 1.0/8; }
  budget *= pace.perms;
  if (2*pace.average > budget) budget = 2*pace.average;
  /* A long frame, or no frames at all (loading): a share of the time, so that
  ** the work goes on but does not make the frame much longer still. */
  frame = (double)(pace.step - pace.start);
  if (frame > 16*pace.perms) budget += (frame - 16*pace.perms)*share;
  return (double)pace.used >= budget;
}

static void pace_phase(global_State *g, uint64_t plan, uint64_t rate)
{
  g->gmod_gcplan = plan < GMOD_PACE_MINPLAN ? GMOD_PACE_MINPLAN : plan;
  g->gmod_gcrate = rate > GMOD_PACE_STOCK ? GMOD_PACE_STOCK : (uint32_t)rate;
  g->gmod_gcwork = 0;
  g->gmod_gcused = 0;
  gmod_pace_restart(g);
}

void gmod_pace_atomic(global_State *g)
{
  uint64_t heap = g->gc.total, last = g->gmod_gcheap, work = g->gmod_gcsweep;
  uint64_t bytes = g->gmod_gclive < heap ? g->gmod_gclive : heap;
  g->gmod_gcall += g->gmod_gcwork;
  g->gmod_gcmark = g->gmod_gcwork;
  g->gmod_gcheap = heap;
  if (last && heap > last) work = (uint64_t)((double)work * heap / last);
  bytes = bytes/2 + 1;
  pace_phase(g, bytes, (work + work/8)*256/bytes + 1);
}

void gmod_pace_cycle(global_State *g)
{
  g->gmod_gcall += g->gmod_gcwork;
  g->gmod_gcsweep = g->gmod_gcwork;
  g->gmod_gclive = g->gc.estimate;
  g->gmod_gcwork = 0;
  g->gmod_gccycles++;
}

/* Count allocations from here on. */
void gmod_pace_restart(global_State *g)
{
  g->gmod_gcowed = 0;
  g->gmod_gclast = g->gc.total;
}

int gmod_pace_begin(global_State *g)
{
  uint64_t alloc;
  uint32_t rate;
  if (g->gc.state == GCSpause) {
    pace_phase(g, g->gmod_gcmark*100/LUAI_GCMUL, GMOD_PACE_STOCK);
    g->gmod_gclast = g->gc.total - GMOD_PACE_INTERVAL;
  }
  alloc = g->gc.total > g->gmod_gclast ? g->gc.total - g->gmod_gclast : 0;
  g->gmod_gcused += alloc;
  rate = g->gmod_gcused > g->gmod_gcplan ? GMOD_PACE_STOCK : g->gmod_gcrate;
  g->gmod_gcowed += (int64_t)(alloc*rate/256);
  pace.step = gmod_ticks();
  if (pace_overbudget(g)) {
    g->gmod_gcheld++;
    return 0;
  }
  return 1;
}

int gmod_pace_due(global_State *g)
{
  return !pace_overbudget(g);
}

int gmod_pace_timeup(global_State *g)
{
  UNUSED(g);
  return pace.perms != 0 && (double)(gmod_ticks() - pace.step) > pace.perms/4;
}

void gmod_pace_end(global_State *g, int cycleend)
{
  pace.used += gmod_ticks() - pace.step;
  g->gmod_gclast = g->gc.total;
  if (!cycleend) g->gc.threshold = g->gc.total + GMOD_PACE_INTERVAL;
}

lua_State *gmod_gcoff_L;

LUA_API lua_State *gmod_mainthread(lua_State *L)
{
  return mainthread(G(L));
}

/* Kept as the state's main thread, which gmod_gcoff_ready and lua_close compare
** with. A coroutine given here may be collected while the pointer is in use. */
LUA_API void gmod_gcoff_state(lua_State *L)
{
  gmod_gcoff_L = L ? mainthread(G(L)) : NULL;
}

LUA_API lua_State *gmod_gcoff_getstate(void)
{
  return gmod_gcoff_L;
}

/* -- GC phase timers and state --------------------------------------------- */

GmodGcTimer volatile gmod_gctimer;

LUA_API void gmod_set_gctimer(void (*fn)(lua_State *L, int phase, uint64_t ticks))
{
  gmod_gctimer = fn;
}

uint64_t gmod_ticks(void)
{
#if defined(_MSC_VER)
  return __rdtsc();
#else
  return __builtin_ia32_rdtsc();
#endif
}

GmodGcSlowFn volatile gmod_gcslow;
uint64_t gmod_gcslowticks;

LUA_API void gmod_set_gcslow(void (*fn)(lua_State *L, const GmodGcSlow *s), uint64_t minticks)
{
  gmod_gcslowticks = minticks;
  gmod_gcslow = fn;
}

uint64_t gmod_cputicks(void)
{
#if defined(_MSC_VER)
  ULONG64 cycles = 0;
  QueryThreadCycleTime(GetCurrentThread(), &cycles);
  return cycles;
#else
  return gmod_ticks();
#endif
}

LUA_API void *gmod_G(lua_State *L)
{
  return G(L);
}

LUA_API void gmod_gcstate(lua_State *L, GmodGcState *s, int weak)
{
  global_State *g = G(L);
  GCobj *o;
  memset(s, 0, sizeof(*s));
  s->total = g->gc.total;
  s->strnum = g->str.num;
  s->strmask = g->str.mask;
  s->strhalving = g->gmod_strhalf != NULL;
  s->state = g->gc.state;
  s->pause = (int)g->gc.pause;
  s->stepmul = (int)g->gc.stepmul;
  s->cycles = g->gmod_gccycles;
  s->held = g->gmod_gcheld;
  s->offwork = g->gmod_gcoffwork;
  s->work = g->gmod_gcall + g->gmod_gcwork;
  s->plan = gmod_pace_on(g) ? g->gmod_gcplan : 0;
  s->rate = gmod_pace_on(g) ? g->gmod_gcrate : 0;
  s->udmoved = g->gmod_udmoved;
  s->udback = g->gmod_udback;
  /* The weak tables found by the last mark phase, linked through gclist;
  ** complete from the end of atomic until propagation starts again. */
  for (o = weak ? gcref(g->gc.weak) : NULL; o && s->weak < 1000000; o = gcref(gco2tab(o)->gclist)) {
    GCtab *t = gco2tab(o);
    uint64_t sz = (uint64_t)t->asize + t->hmask + 1;
    s->weak++;
    s->weakslots += sz;
    if (sz > s->weakbig[0]) {
      s->weakbig[2] = s->weakbig[1]; s->weakbig[1] = s->weakbig[0]; s->weakbig[0] = sz;
    } else if (sz > s->weakbig[1]) {
      s->weakbig[2] = s->weakbig[1]; s->weakbig[1] = sz;
    } else if (sz > s->weakbig[2]) {
      s->weakbig[2] = sz;
    }
  }
}

/* -- JIT monitor ------------------------------------------------------------ */

GmodJitAbortFn volatile gmod_jitabort;

LUA_API void gmod_set_jitabort(void (*fn)(const GmodJitAbort *a))
{
  gmod_jitabort = fn;
}

GmodJitEventFn volatile gmod_jitevent;

LUA_API void gmod_set_jitevent(void (*fn)(const GmodJitEvent *e))
{
  gmod_jitevent = fn;
}

int gmod_jitcov = GMOD_JC_ALL;

LUA_API void gmod_set_jitcov(int mask)
{
  gmod_jitcov = mask & GMOD_JC_ALL;
}

GmodTypeCheckFn gmod_typecheck;

LUA_API void gmod_set_typecheck(GmodTypeCheckFn fn)
{
  gmod_typecheck = fn;
}

GmodObjectCallFn gmod_objectcall;

LUA_API void gmod_set_objectcall(GmodObjectCallFn fn)
{
  gmod_objectcall = fn;
}

int32_t lj_gmod_objint(const void *a, const void *b, void *ask)
{
  return ((GmodAskInt)ask)(a, b);
}

/* The table under a registry reference, NULL if there is none. */
static GCtab *obj_reftab(lua_State *L, int ref)
{
  cTValue *tv = ref < 0 ? NULL : lj_tab_getint(tabV(registry(L)), ref);
  return tv && tvistab(tv) ? tabV(tv) : NULL;
}

GCtab *lj_gmod_objtab(lua_State *L, const void *a, const void *b, void *ask)
{
  return obj_reftab(L, ((GmodAskInt)ask)(a, b));
}

/* As lua_pushstring. The trace does its GC steps itself. */
GCstr *lj_gmod_objstr(lua_State *L, const void *a, const void *b, void *ask)
{
  const char *str = ((GmodAskString)ask)(a, b);
  return str ? lj_str_newz(L, str) : NULL;
}

/* As lua_pushnumber. */
double lj_gmod_objnum(const void *a, const void *b, void *ask)
{
  TValue tv;
  setnumV(&tv, ((GmodAskNumber)ask)(a, b));
  if (LJ_UNLIKELY(tvisnan(&tv)))
    setnanV(&tv);  /* Canonicalize injected NaNs. */
  return numV(&tv);
}

/* As lua_newuserdata, called by the C function fn, and lua_setmetatable. NULL
** if the function has to be called; nothing has been allocated then. */
GCudata *lj_gmod_objnew(lua_State *L, const void *a, const void *b, void *ask,
			GCfunc *fn)
{
  GmodStruct s;
  GCtab *mt;
  GCudata *ud;
  char *block;
  if (!((GmodAskStruct)ask)(&s, a, b) || !(mt = obj_reftab(L, s.metatable)))
    return NULL;
  ud = lj_udata_new(L, GMOD_BLOCK_SIZE, tabref(fn->c.env));
  block = (char *)uddata(ud);
  *(void **)block = block + GMOD_BLOCK_STRUCT;
  *(uint8_t *)(block + GMOD_BLOCK_TYPE) = (uint8_t)s.type;
  memcpy(block + GMOD_BLOCK_STRUCT, s.value, sizeof(s.value));
  setgcref(ud->metatable, obj2gco(mt));
  lj_gc_objbarrier(L, ud, mt);
  gmod_udata_setmt(L, ud);
  return ud;
}

LUA_API void gmod_jitstate(lua_State *L, GmodJitState *s)
{
  memset(s, 0, sizeof(*s));
#if LJ_HASJIT
  {
    jit_State *J = L2J(L);
    MSize i;
    s->on = (J->flags & JIT_F_ON) != 0;
    s->sizetrace = J->sizetrace;
    for (i = 1; i < J->sizetrace; i++)
      if (gcref(J->trace[i])) s->alive++;
    s->hotloop = J->param[JIT_P_hotloop];
    s->maxtrace = J->param[JIT_P_maxtrace];
    s->maxmcode = J->param[JIT_P_maxmcode];
    s->flushes = G(L)->gmod_jitflushes;
  }
#endif
}

#endif
