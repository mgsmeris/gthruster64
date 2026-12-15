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
#include "lj_tab.h"
#include "lj_jit.h"
#include "lj_udata.h"
#include "lj_dispatch.h"

#if defined(_MSC_VER)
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

/* -- Userdata off the finalizer walk (lj_gmod.h) --------------------------- */

static int gmod_udmove = 1;

LUA_API void gmod_set_udmove(int on)
{
  gmod_udmove = on;
}

/* After lua_setmetatable on a userdata. */
void gmod_udata_setmt(lua_State *L, GCudata *ud)
{
  global_State *g = G(L);
  GCtab *mt = tabref(ud->metatable);
  if (ud->unused2) {  /* Moved already: the new metatable decides. */
    if (gmod_hasgckey(g, mt))
      g->gmod_udrecheck = 1;
    else if (mt)
      mt->marked |= GMOD_GC_WATCHMT;
    return;
  }
  /* Only the newest userdata can be unlinked in O(1). */
  if (!gmod_udmove || !mt || ud->udtype != UDTYPE_USERDATA ||
      (ud->marked & LJ_GC_FINALIZED) ||
      gcref(mainthread(g)->nextgc) != obj2gco(ud) || gmod_hasgckey(g, mt))
    return;
  mt->marked |= GMOD_GC_WATCHMT;
  setgcrefr(mainthread(g)->nextgc, ud->nextgc);
  if (g->gc.state == GCSsweep) {
    /* The sweep keeps a cursor into the object list and has swept everything
    ** in front of it, where the userdata goes now: do what it does to a live
    ** object (it is live: the caller holds it), and keep the cursor on the
    ** list if it pointed into this userdata. */
    if (mref(g->gc.sweep, GCRef) == &ud->nextgc)
      setmref(g->gc.sweep, &mainthread(g)->nextgc);
    makewhite(g, obj2gco(ud));
  }
  setgcrefr(ud->nextgc, g->gc.root);  /* Where every new object goes. */
  setgcref(g->gc.root, obj2gco(ud));
  ud->unused2 = 1;
  g->gmod_udmoved++;
}

/* Before the finalizer walk: a watched metatable got a __gc key, or a moved
** userdata got a metatable with one. Moved userdata sit in front of the main
** thread on the object list; those whose metatable has a __gc key now go back
** to the walk, so finalizers run exactly as without the move. */
void gmod_udata_recheck(global_State *g)
{
  GCobj *mainth = obj2gco(mainthread(g)), *o;
  GCRef *p = &g->gc.root;
  if (!g->gmod_udrecheck)
    return;
  g->gmod_udrecheck = 0;
  while ((o = gcref(*p)) != NULL && o != mainth) {
    GCudata *ud = gco2ud(o);
    if (o->gch.gct == ~LJ_TUDATA && ud->unused2 &&
	gmod_hasgckey(g, tabref(ud->metatable))) {
      setgcrefr(*p, ud->nextgc);
      if (mref(g->gc.sweep, GCRef) == &ud->nextgc)
	setmref(g->gc.sweep, p);  /* The sweep's cursor stays on its object. */
      ud->unused2 = 0;
      setgcrefr(ud->nextgc, mainthread(g)->nextgc);
      setgcref(mainthread(g)->nextgc, o);
      g->gmod_udback++;
    } else {
      p = &o->gch.nextgc;
    }
  }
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
  s->state = g->gc.state;
  s->pause = (int)g->gc.pause;
  s->stepmul = (int)g->gc.stepmul;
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
