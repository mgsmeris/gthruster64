/*
** gthruster64: which Lua costs how much time (lj_gmodapi.h, native/luacost.h).
**
** A timer thread asks for a sample; it never looks at a Lua state. The game
** thread takes the sample itself at the next poll. The interpreter polls where
** the running function changes: at function headers, returns, tail calls and
** after a C function, and at the start and end of machine code (vm_x64.dasc).
** What passed since the last poll belongs to one function, so the time asked
** for goes to the right one however long it ran.
**
** Machine code has no polls. For it the timer notes the program counter, and
** the poll at the end of the trace maps that to a snapshot, which names all
** functions inlined at that place. Recording and compiling are not touched.
**
** Everything here reads the state only: no value is made, no string interned,
** no stack slot written, no hook used.
*/

#define lj_gmodcost_c
#define LUA_CORE

#include "lj_obj.h"

#if LUAJIT_GMOD && LJ_HASJIT

#include <intrin.h>
#include <string.h>

#include "lj_gc.h"
#include "lj_func.h"
#include "lj_tab.h"
#include "lj_frame.h"
#include "lj_bc.h"
#include "lj_ir.h"
#include "lj_jit.h"
#include "lj_iropt.h"
#include "lj_trace.h"
#include "lj_dispatch.h"
#include "lj_gmod.h"

#define COST_FRAMES	128	/* Deeper stacks lose their oldest frames. */
#define COST_STATES	4	/* Client, server, menu; one more while one is remade. */
#define COST_TRACES	32768
#define COST_ALLOCS	16

int gmod_cost_on;
volatile uint32_t gmod_cost_pending;
GmodCostTick gmod_cost_ticks[GMOD_COST_TICKS];
volatile uint32_t gmod_cost_head;
static uint32_t cost_tail;
volatile uintptr_t gmod_cost_mclo = ~(uintptr_t)0, gmod_cost_mchi;
int64_t gmod_cost_allocleft = INT64_MAX;

static GmodCostHooks hooks;
static uint32_t cost_tid;
static lua_State *cost_entry;	/* The thread of the engine's innermost call. */

/* -- Where the machine code of each trace is ------------------------------ */

typedef struct CostTrace { uintptr_t lo; uint32_t size, no; } CostTrace;
typedef struct CostMap {
  global_State *g;
  uint32_t n;
  CostTrace t[COST_TRACES];	/* Highest address first: new code comes last. */
} CostMap;
static CostMap cost_map[COST_STATES];

static CostMap *map_get(global_State *g)
{
  int i;
  for (i = 0; i < COST_STATES; i++)
    if (cost_map[i].g == g) return &cost_map[i];
  return NULL;
}

/* Number of traces that begin above the address. */
static uint32_t map_above(const CostMap *m, uintptr_t addr)
{
  uint32_t lo = 0, hi = m->n;
  while (lo < hi) {
    uint32_t mid = (lo + hi) >> 1;
    if (m->t[mid].lo > addr) lo = mid+1; else hi = mid;
  }
  return lo;
}

static void map_add(CostMap *m, const GCtrace *T)
{
  uintptr_t lo = (uintptr_t)T->mcode;
  uint32_t i;
  if (m->n == COST_TRACES || T->szmcode == 0) return;
  i = map_above(m, lo);
  memmove(&m->t[i+1], &m->t[i], (m->n - i)*sizeof(CostTrace));
  m->n++;
  m->t[i].lo = lo; m->t[i].size = (uint32_t)T->szmcode; m->t[i].no = T->traceno;
  if (lo < gmod_cost_mclo) gmod_cost_mclo = lo;
  if (lo + T->szmcode > gmod_cost_mchi) gmod_cost_mchi = lo + T->szmcode;
}

static GCtrace *map_find(global_State *g, uintptr_t addr)
{
  const CostMap *m = map_get(g);
  uint32_t i;
  if (!m || addr < gmod_cost_mclo || addr >= gmod_cost_mchi) return NULL;
  i = map_above(m, addr);
  if (i == m->n || addr - m->t[i].lo >= m->t[i].size) return NULL;
  return traceref(G2J(g), m->t[i].no);
}

void gmod_cost_tracenew(global_State *g, const GCtrace *T)
{
  CostMap *m = map_get(g);
  if (m) map_add(m, T);
}

void gmod_cost_tracefree(global_State *g, const GCtrace *T)
{
  CostMap *m = map_get(g);
  if (m) {
    uint32_t i = map_above(m, (uintptr_t)T->mcode);
    if (i < m->n && m->t[i].no == T->traceno) {
      m->n--;
      memmove(&m->t[i], &m->t[i+1], (m->n - i)*sizeof(CostTrace));
    }
  }
}

void gmod_cost_flush(global_State *g)
{
  CostMap *m = map_get(g);
  if (m) m->n = 0;
}

int gmod_cost_attach(lua_State *L)
{
  global_State *g = G(L);
  jit_State *J = G2J(g);
  CostMap *m = map_get(g);
  MSize i;
  if (m) return 1;
  m = map_get(NULL);
  if (!m) return 0;
  m->g = g;
  m->n = 0;
  for (i = J->sizetrace; i > 1; i--)
    if (traceref(J, i-1)) map_add(m, traceref(J, i-1));
  return 1;
}

void gmod_cost_close(global_State *g)
{
  CostMap *m = map_get(g);
  if (!m) return;
  m->g = NULL;
  cost_entry = NULL;
  if (hooks.closed) hooks.closed(g);
}

void gmod_cost_abort(const GmodJitAbort *a)
{
  if (__readgsdword(0x48) == cost_tid) hooks.aborted(a);
}

/* -- The stack of a sample ------------------------------------------------ */

static void frame_str(GmodCostFrame *f, const GCstr *s)
{
  f->arg = strdata(s); f->arglen = s->len; f->argsid = s->sid;
}

static void frame_proto(GmodCostFrame *f, GCproto *pt)
{
  const GCstr *name = proto_chunkname(pt);
  memset(f, 0, sizeof(*f));
  f->id = pt;
  f->chunk = strdata(name); f->chunklen = name->len; f->sid = name->sid;
  f->line = (int32_t)pt->firstline;
}

/* False for functions of the VM itself (pcall, coroutine.resume). */
static int frame_fn(GmodCostFrame *f, GCfunc *fn)
{
  if (isluafunc(fn)) {
    frame_proto(f, funcproto(fn));
    return 1;
  }
  if (bc_op(*mref(fn->c.pc, BCIns)) > BC_FUNCCW) return 0;
  memset(f, 0, sizeof(*f));
  f->id = (const void *)(uintptr_t)fn->c.f;
  f->func = fn;
  return 1;
}

static int stack_walk(lua_State *L, cTValue *frame, GmodCostFrame *f, int n)
{
  cTValue *bot = tvref(L->stack)+LJ_FR2;
  while (frame > bot && n < COST_FRAMES) {
    if (frame_gc(frame) != obj2gco(L) && frame_fn(&f[n], frame_func(frame))) {
      cTValue *at = frame_isvarg(frame) ? frame_prevd(frame) : frame;
      f[n].base = frame+1;
      f[n].slot = (char *)(at-1) - (char *)tvref(L->stack);
      f[n].L = L;
      if (!f[n].func && funcproto(frame_func(frame))->numparams > 0 &&
	  tvisstr(frame+1))
	frame_str(&f[n], strV(frame+1));
      n++;
    }
    if (frame_isvarg(frame)) frame = frame_prevd(frame);
    frame = frame_prev(frame);
  }
  return n;
}

/* The frames of L, then those of the thread that the engine called. */
static int stack_all(lua_State *L, cTValue *frame, GmodCostFrame *f)
{
  int n = stack_walk(L, frame, f, 0);
  if (L != cost_entry && cost_entry && G(cost_entry) == G(L))
    n = stack_walk(cost_entry, cost_entry->base-1, f, n);
  return n;
}

/* The prototype a bytecode position in a trace belongs to: the trace keeps
** every function it inlined as a constant.
*/
static GCproto *trace_proto(jit_State *J, GCtrace *T, const BCIns *pc)
{
  while (T) {
    GCproto *pt = &gcref(T->startpt)->pt;
    IRRef ref;
    if (pc >= proto_bc(pt) && pc < proto_bc(pt)+pt->sizebc) return pt;
    for (ref = T->nk; ref < REF_TRUE; ref++) {
      IRIns *ir = &T->ir[ref];
      if (ir->o == IR_KGC) {
	pt = NULL;
	if (irt_type(ir->t) == IRT_FUNC) {
	  GCfunc *fn = ir_kfunc(ir);
	  if (isluafunc(fn)) pt = funcproto(fn);
	} else if (irt_type(ir->t) == IRT_PROTO) {
	  pt = &ir_kgc(ir)->pt;
	}
	if (pt && pc >= proto_bc(pt) && pc < proto_bc(pt)+pt->sizebc) return pt;
      }
      if (irt_is64(ir->t) && ir->o != IR_KNULL) ref++;  /* Its value. */
    }
    if (T->root == 0 || T->ir[REF_BASE].op1 == 0) break;
    T = traceref(J, T->ir[REF_BASE].op1);  /* The parent of a side trace. */
  }
  return NULL;
}

static const SnapEntry *snap_entry(const SnapEntry *map, MSize nent, BCReg s)
{
  MSize i;
  for (i = nent; i-- > 0; )
    if (snap_slot(map[i]) == s) return &map[i];
  return NULL;
}

/* The functions inlined in a trace at a machine code address, innermost first. */
static int trace_walk(jit_State *J, GCtrace *T, uintptr_t addr, GmodCostFrame *f)
{
  uintptr_t ofs = addr - (uintptr_t)T->mcode;
  SnapNo lo = 0, hi = T->nsnap;
  const SnapShot *snap;
  const SnapEntry *map;
  const BCIns *pc;
  uint64_t pcbase;
  ptrdiff_t s;
  int n = 0;
  while (lo < hi) {  /* The last snapshot at or before the address. */
    SnapNo mid = (lo+hi) >> 1;
    if (ofs < T->snap[mid].mcofs) hi = mid; else lo = mid+1;
  }
  snap = &T->snap[lo ? lo-1 : 0];
  map = &T->snapmap[snap->mapofs];
  memcpy(&pcbase, &map[snap->nent], sizeof(pcbase));
  pc = (const BCIns *)(uintptr_t)(pcbase >> 8);
  s = (ptrdiff_t)(pcbase & 0xff) + 1;  /* Slot of the innermost frame. */
  while (n < COST_FRAMES/2) {
    const SnapEntry *e;
    uint64_t link;
    GCproto *pt = pc ? trace_proto(J, T, pc) : NULL;
    if (pt) {
      frame_proto(&f[n], pt);
      e = snap_entry(map, snap->nent, (BCReg)(s+1));
      if (e && irref_isk(snap_ref(*e)) && T->ir[snap_ref(*e)].o == IR_KGC &&
	  irt_isstr(T->ir[snap_ref(*e)].t))
	frame_str(&f[n], ir_kstr(&T->ir[snap_ref(*e)]));
      n++;
    }
    if (s <= 1) break;
    e = snap_entry(map, snap->nent, (BCReg)s);
    if (!e || !(*e & SNAP_FRAME) || !irref_isk(snap_ref(*e))) break;
    link = ir_k64(&T->ir[snap_ref(*e)])->u64;
    if ((link & FRAME_TYPEP) == FRAME_VARG) {  /* The real link is below. */
      s -= (ptrdiff_t)(link >> 3);
      if (s <= 1) break;
      e = snap_entry(map, snap->nent, (BCReg)s);
      if (!e || !(*e & SNAP_FRAME) || !irref_isk(snap_ref(*e))) break;
      link = ir_k64(&T->ir[snap_ref(*e)])->u64;
    }
    if ((link & FRAME_TYPE) == FRAME_LUA) {
      pc = (const BCIns *)(uintptr_t)link;
      s -= 1+LJ_FR2+(ptrdiff_t)bc_a(pc[-1]);
    } else if ((link & FRAME_TYPEP) == FRAME_CONT) {
      e = snap_entry(map, snap->nent, (BCReg)(s-2));
      pc = e && irref_isk(snap_ref(*e)) && ir_isk64(&T->ir[snap_ref(*e)]) ?
	   (const BCIns *)(uintptr_t)ir_k64(&T->ir[snap_ref(*e)])->u64 : NULL;
      s -= (ptrdiff_t)(link >> 3);
    } else {  /* An inlined pcall. */
      pc = NULL;
      s -= (ptrdiff_t)(link >> 3);
    }
  }
  return n;
}

/* -- Taking samples ------------------------------------------------------- */

typedef struct CostAlloc { uint64_t bytes; uintptr_t pc; } CostAlloc;
static CostAlloc cost_allocs[COST_ALLOCS];
static uint32_t cost_nalloc;
static int64_t cost_allocstep;	/* Bytes between the last sample and the next. */
static uint32_t cost_rand = 2463534242u;

static GmodCostFrame cost_real[COST_FRAMES], cost_inl[COST_FRAMES+COST_FRAMES/2];

static void sample_out(lua_State *L, const GmodCostFrame *f, int n, int compiled,
		       uint64_t ticks, uint64_t bytes)
{
  GmodCostSample s;
  s.L = L; s.g = G(L);
  s.frames = f; s.nframes = n;
  s.compiled = compiled;
  s.ticks = ticks; s.bytes = bytes;
  hooks.sample(&s);
}

static void sample_trace(lua_State *L, GCtrace *T, uintptr_t addr, int nreal,
			 uint64_t ticks, uint64_t bytes)
{
  int i, n = trace_walk(L2J(L), T, addr, cost_inl);
  /* Below the trace are the callers of the function it began in; when that
  ** has returned already, the whole stack.
  */
  int below = 0;
  if (n > 0) {
    for (i = 0; i < nreal; i++)
      if (cost_real[i].id == cost_inl[n-1].id) {
	GmodCostFrame *f = &cost_inl[n-1];
	if (cost_real[i].arg) {
	  f->arg = cost_real[i].arg; f->arglen = cost_real[i].arglen;
	  f->argsid = cost_real[i].argsid;
	}
	f->base = cost_real[i].base; f->slot = cost_real[i].slot;
	f->L = cost_real[i].L;
	below = i+1;
	break;
      }
  }
  memcpy(&cost_inl[n], &cost_real[below], (nreal-below)*sizeof(GmodCostFrame));
  sample_out(L, cost_inl, n+nreal-below, 1, ticks, bytes);
}

/* Called by the interpreter and at trace exits when a sample was asked for.
** site: GMOD_COST_*, for a trace exit with the trace's number above it.
*/
void gmod_cost_poll(lua_State *L, TValue *base, uint32_t site)
{
  global_State *g = G(L);
  uint32_t head, i, traceno = site >> 4;
  uint64_t ticks = 0, bytes = 0;
  cTValue *frame = base-1;
  int nreal;
  if (__readgsdword(0x48) != cost_tid) return;
  gmod_cost_pending = 0;
  _ReadWriteBarrier();
  head = gmod_cost_head;
  if (!gmod_cost_on || !map_get(g)) {
    cost_tail = head;
    cost_nalloc = 0;
    return;
  }
  if ((site & 15) == GMOD_COST_ENTER)
    frame = frame_prev(frame);
  else if ((site & 15) == GMOD_COST_TRACE && !traceno && g->vmstate > 0)
    traceno = (uint32_t)g->vmstate;
  nreal = stack_all(L, frame, cost_real);
  if (head - cost_tail > GMOD_COST_TICKS) cost_tail = head - GMOD_COST_TICKS;
  for (; cost_tail != head; cost_tail++) {
    const GmodCostTick *t = &gmod_cost_ticks[cost_tail % GMOD_COST_TICKS];
    GCtrace *T;
    uintptr_t at = t->pc;
    if (!t->weight) continue;
    T = map_find(g, at);
    if (!T && traceno) {  /* In a C function of the VM, called by the trace. */
      for (i = 0; i < GMOD_COST_RETS && !T; i++)
	T = map_find(g, at = t->ret[i]);
      if (!T && (T = traceref(G2J(g), traceno)) != NULL)
	at = (uintptr_t)T->mcode;
    }
    if (T) sample_trace(L, T, at, nreal, t->weight, 0);
    else ticks += t->weight;
  }
  for (i = 0; i < cost_nalloc; i++) {
    GCtrace *T = map_find(g, cost_allocs[i].pc);
    if (T) sample_trace(L, T, cost_allocs[i].pc, nreal, 0, cost_allocs[i].bytes);
    else bytes += cost_allocs[i].bytes;
  }
  cost_nalloc = 0;
  if ((ticks || bytes) && nreal)
    sample_out(L, cost_real, nreal, 0, ticks, bytes);
}

/* The allocation budget is used up: the function that did it is noted at the
** next poll, for machine code with its address.
*/
void gmod_cost_alloc(global_State *g)
{
  uint64_t bytes;
  CostAlloc *a;
  if (!gmod_cost_on) { gmod_cost_allocleft = INT64_MAX; return; }
  bytes = (uint64_t)(cost_allocstep - gmod_cost_allocleft);
  /* A period that varies cannot fall in step with a loop. */
  cost_rand ^= cost_rand << 13; cost_rand ^= cost_rand >> 17;
  cost_rand ^= cost_rand << 5;
  cost_allocstep = GMOD_COST_ALLOC/2 + (cost_rand & (GMOD_COST_ALLOC-1));
  gmod_cost_allocleft = cost_allocstep;
  if (__readgsdword(0x48) != cost_tid) return;
  if (cost_nalloc == COST_ALLOCS) {
    cost_allocs[COST_ALLOCS-1].bytes += bytes;
    return;
  }
  a = &cost_allocs[cost_nalloc++];
  a->bytes = bytes;
  a->pc = 0;
  if (mref(g->jit_base, void)) {
    const uintptr_t *sp = (const uintptr_t *)_AddressOfReturnAddress();
    const uintptr_t *end = (const uintptr_t *)__readgsqword(8);  /* Stack base. */
    int i;
    for (i = 0; i < GMOD_COST_SCAN && sp < end; i++, sp++)
      if (map_find(g, *sp)) { a->pc = *sp; break; }
  }
  gmod_cost_pending = 1;
}

/* -- Exact times ---------------------------------------------------------- */

uint64_t gmod_cost_begin(void)
{
  return gmod_cost_on && __readgsdword(0x48) == cost_tid ? __rdtsc() : 0;
}

/* The collector and the compiler: their time is known, so samples asked for
** in it are dropped.
*/
void gmod_cost_end(lua_State *L, int what, uint64_t t0, int done)
{
  uint64_t t = __rdtsc() - t0;
  uint32_t i, head = gmod_cost_head;
  for (i = head; i != cost_tail && head - i < GMOD_COST_TICKS; ) {
    GmodCostTick *tick = &gmod_cost_ticks[--i % GMOD_COST_TICKS];
    if (tick->time < t0) break;
    tick->weight = 0;
  }
  if (gmod_cost_on) hooks.span(G(L), what, t, done);
}

/* Instead of a C function whose calls are counted (BC_FUNCCW). */
int gmod_cost_wrapf(lua_State *L, lua_CFunction f)
{
  uint64_t t0 = gmod_cost_begin();
  int n = f(L);
  if (t0 && gmod_cost_on && !hooks.ccall(G(L), f, __rdtsc() - t0)) {
    GCfunc *fn = curr_func(L);
    if (iscfunc(fn) && fn->c.f == f) setmref(fn->c.pc, &G(L)->bc_cfunc_ext);
  }
  return n;
}

/* Only called for the innermost frame of a sample, whose function is alive. */
int gmod_cost_count(lua_State *L, const void *func)
{
  global_State *g = G(L);
  GCfunc *fn = (GCfunc *)func;
  if (mref(fn->c.pc, BCIns) == &g->bc_cfunc_timed) return 1;
  if (mref(fn->c.pc, BCIns) != &g->bc_cfunc_ext || g->wrapf != (lua_CFunction)gmod_cost_wrapf ||
      bc_op(g->bc_cfunc_ext) != BC_FUNCC) return 0;
  setmref(fn->c.pc, &g->bc_cfunc_timed);
  return 1;
}

/* -- The engine's calls --------------------------------------------------- */

/* Functions the engine fetched by name, newest at cost_keyat-1. */
#define COST_KEYS	8
static struct { const GCfunc *fn; char key[GMOD_COST_KEY]; } cost_keys[COST_KEYS];
static uint32_t cost_keyat;

void gmod_cost_fetched(cTValue *key, cTValue *v)
{
  uint32_t i = cost_keyat % COST_KEYS;
  if (__readgsdword(0x48) != cost_tid || !tvisstr(key) ||
      strV(key)->len >= GMOD_COST_KEY) return;
  cost_keys[i].fn = funcV(v);
  memcpy(cost_keys[i].key, strVdata(key), strV(key)->len+1);
  cost_keyat++;
}

/* Describes the function that lua_pcall is about to call. */
void gmod_cost_call(lua_State *L, int nargs, GmodCostCall *c)
{
  cTValue *o = L->top - nargs - 1;
  uint32_t i;
  memset(c, 0, sizeof(*c));
  c->slot = (char *)o - (char *)tvref(L->stack);
  c->udtype = -1;
  cost_entry = L;
  if (!tvisfunc(o) || !frame_fn(&c->fn, funcV(o))) return;
  for (i = 1; i <= COST_KEYS; i++)
    if (cost_keys[(cost_keyat-i) % COST_KEYS].fn == funcV(o)) {
      memcpy(c->key, cost_keys[(cost_keyat-i) % COST_KEYS].key, GMOD_COST_KEY);
      break;
    }
  if (nargs > 0) {
    if (tvisstr(o+1)) frame_str(&c->fn, strV(o+1));
    else if (tvisudata(o+1) && udataV(o+1)->len >= sizeof(void *)+1)
      c->udtype = ((const uint8_t *)uddata(udataV(o+1)))[sizeof(void *)];
  }
  c->arg2table = nargs > 1 && tvistab(o+2);
}

void gmod_cost_setentry(lua_State *L)
{
  cost_entry = L;
}

void *gmod_cost_state(lua_State *L) { return G(L); }

/* A string in a slot of a frame of the current sample. */
int gmod_cost_slot(const GmodCostFrame *f, int slot, GmodCostFrame *out)
{
  cTValue *o = (cTValue *)f->base;
  if (!o || !f->L || o+slot >= tvref(f->L->maxstack) || !tvisstr(o+slot)) return 0;
  frame_str(out, strV(o+slot));
  return 1;
}

/* -- Names ---------------------------------------------------------------- */

static cTValue *tab_named(const GCtab *t, const char *name)
{
  Node *node = noderef(t->node);
  size_t len = strlen(name);
  MSize i;
  for (i = 0; i <= t->hmask; i++)
    if (tvisstr(&node[i].key) && !tvisnil(&node[i].val) &&
	strV(&node[i].key)->len == len &&
	!memcmp(strVdata(&node[i].key), name, len))
      return &node[i].val;
  return NULL;
}

/* The function lib.name (lib NULL: name alone) of the global table. */
int gmod_cost_global(lua_State *L, const char *lib, const char *name, GmodCostFrame *f)
{
  const GCtab *t = tabref(mainthread(G(L))->env);
  cTValue *o = lib ? tab_named(t, lib) : NULL;
  if (lib) {
    if (!o || !tvistab(o)) return 0;
    t = tabV(o);
  }
  o = tab_named(t, name);
  return o && tvisfunc(o) && frame_fn(f, funcV(o));
}

static void names_tab(const GCtab *t, const char *lib, GmodCostNameFn fn, void *ctx)
{
  Node *node = noderef(t->node);
  MSize i;
  for (i = 0; i <= t->hmask; i++)
    if (tvisstr(&node[i].key) && tvisfunc(&node[i].val) &&
	iscfunc(funcV(&node[i].val)))
      fn(ctx, lib, strVdata(&node[i].key), funcV(&node[i].val)->c.f);
}

/* Names every C function of the global table, its libraries and the metatables. */
void gmod_cost_names(lua_State *L, GmodCostNameFn fn, void *ctx)
{
  global_State *g = G(L);
  const GCtab *top[2];
  int k;
  top[0] = tabref(mainthread(g)->env);
  top[1] = tabV(registry(L));
  for (k = 0; k < 2; k++) {
    Node *node = noderef(top[k]->node);
    MSize i;
    names_tab(top[k], NULL, fn, ctx);
    for (i = 0; i <= top[k]->hmask; i++)
      if (tvisstr(&node[i].key) && tvistab(&node[i].val) &&
	  tabV(&node[i].val) != top[0] && tabV(&node[i].val)->hmask < 4096)
	names_tab(tabV(&node[i].val), strVdata(&node[i].key), fn, ctx);
  }
}

/* -- On and off ----------------------------------------------------------- */

void gmod_cost_start(const GmodCostHooks *h)
{
  hooks = *h;
  cost_tid = __readgsdword(0x48);
  cost_tail = gmod_cost_head;
  cost_nalloc = 0;
  cost_entry = NULL;
  cost_allocstep = gmod_cost_allocleft = GMOD_COST_ALLOC;
  gmod_cost_on = 1;
}

/* The caller has stopped its timer. */
void gmod_cost_stop(void)
{
  int i;
  gmod_cost_on = 0;
  gmod_cost_pending = 0;
  gmod_cost_allocleft = INT64_MAX;
  for (i = 0; i < COST_STATES; i++) cost_map[i].g = NULL;
}

#endif
