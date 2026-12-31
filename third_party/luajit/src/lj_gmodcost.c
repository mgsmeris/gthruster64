/*
** gthruster64: which Lua costs how much time (lj_gmodapi.h, native/luacost.h).
**
** A timer thread asks for a sample; it never looks at a Lua state. The game
** thread takes the sample itself at the next poll, a place where the running
** function changes: a function header, a return, a tail call, the start of
** machine code, the end of a C function. What ran until there was one function,
** so the time asked for goes to the right one however long it ran.
**
** The polls are dispatch targets of their own (vm_x64.dasc, vm_cost_*). The
** game thread puts them before the usual ones when a sample is due, and the
** first poll takes them out. Only that of C functions stays while recording is
** on; while it is off the interpreter has no trace of any.
**
** Machine code has no polls. For it the timer has the program counter noted,
** and the next poll maps that to a snapshot, which names all functions inlined
** at that place. Recording and compiling are not touched.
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
#include "lj_vm.h"
#include "lj_alloc.h"
#include "lj_ff.h"
#include "lj_gmod.h"
#include "lj_gmodcost.h"

#define COST_FRAMES	128	/* Deeper stacks lose their oldest frames. */
#define COST_STATES	4	/* Client, server, menu; one more while one is remade. */
#define COST_TRACES	32768
#define COST_ALLOCS	16
#define COST_HELD	16384	/* Upvalues one reading of the names looks at. */

int gmod_cost_on;
int gmod_cost_exact = 1;
GmodCostCtl gmod_cost_ctl;
GmodCostTick gmod_cost_ticks[GMOD_COST_TICKS];
volatile uint32_t gmod_cost_head;
static uint32_t cost_tail;
volatile uintptr_t gmod_cost_mclo = ~(uintptr_t)0, gmod_cost_mchi;

static GmodCostHooks hooks;
static uint32_t cost_tid;
static uintptr_t cost_asmsize;	/* Of the interpreter. */
lua_State *gmod_cost_entry;
static uint64_t cost_allocated;
static int64_t cost_allocleft;

typedef struct CostTrace { uintptr_t lo; uint32_t size, no; } CostTrace;
/* Where gmod_cost_names goes on: in the global table or the registry, at
** which of its nodes, and at which node of the table that one holds.
*/
typedef struct CostHeld { MSize top, node, sub; } CostHeld;
typedef struct CostState {	/* global_State.gmod_cost */
  GmodCostCtl *ctl;		/* These two are known to vm_x64.dasc. */
  ASMFunction next[GG_LEN_DDISP];  /* What the vm_cost_* targets go on to. */
  global_State *g;
  int laid;			/* The targets are in the dispatch table. */
  uint32_t polls;	/* polls_lay did its work. */
  uint32_t inlua;	/* ctl.inlua before the table was changed. */
  lua_Alloc allocf;		/* The state's own. */
  void *allocd;
  CostHeld held;
  uint32_t n;
  CostTrace t[COST_TRACES];	/* Highest address first: new code comes last. */
} CostMap;
static CostMap cost_map[COST_STATES];

static CostMap *map_get(global_State *g)
{
  return (CostMap *)g->gmod_cost;
}

int gmod_cost_attached(lua_State *L)
{
  return map_get(G(L)) != NULL;
}

/* -- The dispatch targets that poll --------------------------------------- */

static const struct { uint8_t op; ASMFunction f; } cost_targets[] = {
  { BC_FUNCF, lj_vm_cost_enter }, { BC_IFUNCF, lj_vm_cost_enter },
  { BC_JFUNCF, lj_vm_cost_enter }, { BC_FUNCV, lj_vm_cost_enter },
  { BC_IFUNCV, lj_vm_cost_enter }, { BC_JFUNCV, lj_vm_cost_enter },
  { BC_RETM, lj_vm_cost_leave }, { BC_RET, lj_vm_cost_leave },
  { BC_RET0, lj_vm_cost_leave }, { BC_RET1, lj_vm_cost_leave },
  { BC_CALLT, lj_vm_cost_leave }, { BC_CALLMT, lj_vm_cost_leave },
  { BC_JFORI, lj_vm_cost_leave }, { BC_JFORL, lj_vm_cost_leave },
  { BC_JITERL, lj_vm_cost_leave }, { BC_JLOOP, lj_vm_cost_leave }
};
#define COST_NTARGETS	(sizeof(cost_targets)/sizeof(cost_targets[0]))

/* Lua begins to run, called by C. */
void gmod_cost_enterlua(lua_State *L, int poll)
{
  const CostMap *m = map_get(G(L));
  if (!m || !m->laid || __readgsdword(0x48) != cost_tid) return;
  /* Samples of the C function that calls. */
  if (gmod_cost_ctl.pending && poll) gmod_cost_poll(L, L->base, GMOD_COST_LEAVE);
  gmod_cost_ctl.inlua = 1;
}

/* Back to C code, which may wait alertably: an APC on its way comes first. */
void gmod_cost_leavelua(void)
{
  volatile long *sending = (volatile long *)&gmod_cost_ctl.sending;
  long s;
  gmod_cost_ctl.inlua = 0;
  while ((s = *sending) != 0) {
    if (s == GMOD_COST_COMING)
      _mm_pause();
    else if (_InterlockedCompareExchange(sending, s+GMOD_COST_LEFTONCE, s) == s)
      return;
  }
}

/* The polls are in the dispatch table only from the moment a sample was noted
** until the first of them takes it. An APC may come anywhere in these two.
*/
static void polls_lay(CostMap *m)
{
  ASMFunction *disp = G2GG(m->g)->dispatch;
  uint32_t i;
  if (m->polls || !m->laid) return;
  for (i = 0; i < COST_NTARGETS; i++) {
    ASMFunction f = disp[cost_targets[i].op];
    if (f == cost_targets[i].f) continue;  /* By an APC, just now. */
    m->next[cost_targets[i].op] = f;
    disp[cost_targets[i].op] = cost_targets[i].f;
  }
  m->polls = 1;
}

static void polls_unlay(CostMap *m)
{
  ASMFunction *disp = G2GG(m->g)->dispatch;
  uint32_t i;
  if (!m->polls) return;
  for (i = 0; i < COST_NTARGETS; i++)
    disp[cost_targets[i].op] = m->next[cost_targets[i].op];
  _ReadWriteBarrier();
  m->polls = 0;
}

/* A sample was noted while Lua runs. By the game thread, also in an APC, or
** while it is suspended. In C code the end of the C function takes the sample.
*/
void gmod_cost_ask(void)
{
  lua_State *L = gmod_cost_entry;
  if (gmod_cost_ctl.inlua && L && map_get(G(L))) polls_lay(map_get(G(L)));
}

/* Before and after every change of the table. While a hook is set or a trace is
** recorded the table is left alone: nothing polls, inlua stays 0, no APC comes.
*/
void gmod_cost_unlay(global_State *g)
{
  CostMap *m = map_get(g);
  m->inlua = gmod_cost_ctl.inlua;
  gmod_cost_leavelua();
  polls_unlay(m);
  if (m->laid) G2GG(g)->dispatch[BC_FUNCC] = m->next[BC_FUNCC];
  m->laid = 0;
}

void gmod_cost_overlay(global_State *g, int plain)
{
  CostMap *m = map_get(g);
  if (!plain) return;
  m->next[BC_FUNCC] = G2GG(g)->dispatch[BC_FUNCC];
  G2GG(g)->dispatch[BC_FUNCC] = lj_vm_cost_cfunc;
  m->laid = 1;
  gmod_cost_ctl.inlua = m->inlua;
}

/* -- Where the machine code of each trace is ------------------------------ */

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
  CostMap *m = NULL;
  MSize i;
  if (map_get(g)) return 1;
  for (i = 0; i < COST_STATES; i++)  /* Its old place, if it had one. */
    if (!cost_map[i].g && (!m || cost_map[i].allocd == g->allocd)) m = &cost_map[i];
  if (!m) return 0;
  m->ctl = &gmod_cost_ctl;
  m->g = g;
  m->laid = m->polls = m->inlua = 0;
  memset(&m->held, 0, sizeof(m->held));
  m->n = 0;
  for (i = J->sizetrace; i > 1; i--)
    if (traceref(J, i-1)) map_add(m, traceref(J, i-1));
  m->allocf = g->allocf;
  m->allocd = g->allocd;
  g->gmod_cost = m;
  g->allocf = gmod_cost_allocf;
  gmod_cost_overlay(g, !(g->dispatchmode & ~0x10));  /* DISPMODE_JIT. */
  return 1;
}

static void cost_detach(global_State *g)
{
  CostMap *m = map_get(g);
  gmod_cost_unlay(g);
  g->allocf = m->allocf;
  g->gmod_cost = NULL;
  m->g = NULL;
}

void gmod_cost_close(global_State *g)
{
  if (!map_get(g)) return;
  cost_detach(g);
  gmod_cost_entry = NULL;
  hooks.closed(g);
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

/* A function that runs C code of the game or of a library, whatever number
** the library gave it; not one the VM runs itself (pcall, coroutine.resume).
*/
static int fn_isc(const GCfunc *fn)
{
  return !isluafunc(fn) && bc_op(*mref(fn->c.pc, BCIns)) <= BC_FUNCCW;
}

/* False for functions of the VM itself. */
static int frame_fn(GmodCostFrame *f, GCfunc *fn)
{
  if (isluafunc(fn)) {
    frame_proto(f, funcproto(fn));
    return 1;
  }
  if (!fn_isc(fn)) return 0;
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

/* The thread that resumed L with coroutine.resume or a wrapped function, or
** NULL when C did. Those two call vm_resume from the interpreter, so the C
** frame above the coroutine's first one is that of the thread that resumes.
*/
static lua_State *thread_resumer(lua_State *L)
{
  const char *cf = (const char *)cframe_raw(L->cframe);
  uintptr_t ret;
  if (!cf) return NULL;
  while (cframe_prev(cf)) cf = (const char *)cframe_raw(cframe_prev(cf));
  ret = *(const uintptr_t *)(cf + CFRAME_SIZE - sizeof(uintptr_t));
  if (ret - (uintptr_t)lj_vm_asm_begin >= cost_asmsize) return NULL;
  return *(lua_State *const *)(cf + CFRAME_SIZE + CFRAME_OFS_L);
}

/* The frames of L, then those of the threads that wait for it, up to the one
** that the engine called.
*/
static int stack_all(lua_State *L, cTValue *frame, GmodCostFrame *f)
{
  int n = stack_walk(L, frame, f, 0);
  while (L != gmod_cost_entry && n < COST_FRAMES) {
    lua_State *by = thread_resumer(L);
    if (!by) {  /* Resumed by C: go on where the engine called. */
      if (gmod_cost_entry && G(gmod_cost_entry) == G(L))
	n = stack_walk(gmod_cost_entry, gmod_cost_entry->base-1, f, n);
      break;
    }
    L = by;
    n = stack_walk(L, L->base-1, f, n);
  }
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

/* A C function that runs long gets more ticks than the ring holds. What the
** overwritten ones stood for: as much each as those that are left.
*/
static uint64_t ticks_overwritten(uint32_t head)
{
  uint32_t i, lost = head - cost_tail - GMOD_COST_TICKS;
  uint64_t kept = 0;
  if (head - cost_tail <= GMOD_COST_TICKS) return 0;
  cost_tail = head - GMOD_COST_TICKS;
  for (i = 0; i < GMOD_COST_TICKS; i++) kept += gmod_cost_ticks[i].weight;
  return kept / GMOD_COST_TICKS * lost;
}

/* Called by the vm_cost_* targets when a sample was asked for. site: GMOD_COST_*. */
void gmod_cost_poll(lua_State *L, TValue *base, uint32_t site)
{
  global_State *g = G(L);
  uint32_t head, i;
  uint64_t ticks, bytes = 0;
  cTValue *frame = base-1;
  int nreal;
  if (site == GMOD_COST_WAIT) {
    gmod_cost_leavelua();
    return;
  }
  if (__readgsdword(0x48) != cost_tid) return;
  polls_unlay(map_get(g));  /* First: an APC may lay them again from here on. */
  gmod_cost_ctl.pending = 0;
  _ReadWriteBarrier();
  head = gmod_cost_head;
  if (site == GMOD_COST_ENTER) frame = frame_prev(frame);
  nreal = stack_all(L, frame, cost_real);
  ticks = ticks_overwritten(head);
  for (; cost_tail != head; cost_tail++) {
    const GmodCostTick *t = &gmod_cost_ticks[cost_tail % GMOD_COST_TICKS];
    GCtrace *T;
    uintptr_t at = t->pc;
    if (!t->weight) continue;
    T = map_find(g, at);
    for (i = 0; i < GMOD_COST_RETS && !T && t->ret[i]; i++)
      T = map_find(g, at = t->ret[i]);  /* In C code of the VM that a trace called. */
    if (T) sample_trace(L, T, at, nreal, t->weight, 0);
    else if (t->pc == GMOD_COST_LEFT && nreal && !cost_real[0].func &&
	     ((const GCproto *)cost_real[0].id)->trace)
      sample_out(L, cost_real, nreal, 1, t->weight, 0);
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
static LJ_NOINLINE void cost_alloc(global_State *g)
{
  uint64_t bytes = (uint64_t)(cost_allocstep - cost_allocleft);
  CostAlloc *a;
  /* A period that varies cannot fall in step with a loop. */
  cost_rand ^= cost_rand << 13; cost_rand ^= cost_rand >> 17;
  cost_rand ^= cost_rand << 5;
  cost_allocstep = GMOD_COST_ALLOC/2 + (cost_rand & (GMOD_COST_ALLOC-1));
  cost_allocleft = cost_allocstep;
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
  gmod_cost_ctl.pending = 1;
  gmod_cost_ask();
}

/* Samples of a call that ended before a poll could take them. */
uint64_t gmod_cost_take(void)
{
  uint64_t ticks;
  uint32_t head;
  gmod_cost_ctl.pending = 0;
  _ReadWriteBarrier();
  head = gmod_cost_head;
  ticks = ticks_overwritten(head);
  for (; cost_tail != head; cost_tail++)
    ticks += gmod_cost_ticks[cost_tail % GMOD_COST_TICKS].weight;
  return ticks;
}

/* In place of the state's allocator. The collector's worker thread also frees
** through it, but asks for nothing; it may still be in here when the state has
** its own allocator back, so allocd and allocf stay in the map.
*/
void *gmod_cost_allocf(void *ud, void *p, size_t osz, size_t nsz)
{
  CostMap *m = cost_map;
  while (m->allocd != ud) m++;
  if (nsz > osz && __readgsdword(0x48) == cost_tid) {
    cost_allocated += nsz - osz;
    if ((cost_allocleft -= (int64_t)(nsz - osz)) < 0 && m->g)
      cost_alloc(m->g);
  }
  return m->allocf(ud, p, osz, nsz);
}

lua_Alloc gmod_cost_ownalloc(global_State *g) { return map_get(g)->allocf; }

void gmod_cost_setalloc(global_State *g, lua_Alloc f, void *ud)
{
  map_get(g)->allocf = f;
  map_get(g)->allocd = g->allocd = ud;
}

uint64_t gmod_cost_allocated(void) { return cost_allocated; }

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
    if (head - i == GMOD_COST_TICKS) cost_tail = head;  /* As were the overwritten ones. */
  }
  if (gmod_cost_on) hooks.span(G(L), what, t, done);
}

/* Calls a C function whose calls are counted. */
int gmod_cost_ccall(lua_State *L, lua_CFunction f)
{
  uint64_t t0;
  int n;
  if (!gmod_cost_exact) return f(L);
  t0 = __rdtsc();
  n = f(L);
  if (gmod_cost_on && __readgsdword(0x48) == cost_tid &&
      !hooks.ccall(G(L), f, __rdtsc() - t0))
    gmod_cost_ctl.counted[((uint32_t)(uintptr_t)f >> 4) & (GMOD_COST_COUNTED-1)] = NULL;
  return n;
}

/* 0: another function has its slot. */
int gmod_cost_count(lua_CFunction f)
{
  lua_CFunction *slot =
    &gmod_cost_ctl.counted[((uint32_t)(uintptr_t)f >> 4) & (GMOD_COST_COUNTED-1)];
  if (*slot && *slot != f) return 0;
  *slot = f;
  return 1;
}

/* -- The engine's calls --------------------------------------------------- */

/* The functions the engine fetched last, and the number of the name. */
#define COST_FETCHED	4
static struct { uint64_t fn; uint32_t sid; } cost_fetched[COST_FETCHED];
static uint32_t cost_nfetched;

static LJ_AINLINE void fetched(lua_State *L, uint32_t sid)
{
  cTValue *o = L->top-1;
  if (tvisfunc(o)) {
    uint32_t i = cost_nfetched++ & (COST_FETCHED-1);
    cost_fetched[i].fn = o->u64;
    cost_fetched[i].sid = sid;
  }
}

void gmod_cost_gettable(lua_State *L, int idx)
{
  uint32_t sid = gmod_cost_exact && tvisstr(L->top-1) ? strV(L->top-1)->sid : 0;
  lua_gettable(L, idx);
  if (sid) fetched(L, sid);
}

void gmod_cost_rawget(lua_State *L, int idx)
{
  uint32_t sid = gmod_cost_exact && tvisstr(L->top-1) ? strV(L->top-1)->sid : 0;
  lua_rawget(L, idx);
  if (sid) fetched(L, sid);
}

void gmod_cost_getfield(lua_State *L, int idx, const char *k)
{
  if (gmod_cost_exact) fetched(L, gmod_getfield(L, idx, k));
  else lua_getfield(L, idx, k);
}

__declspec(align(64)) GmodCostSite gmod_cost_sites[GMOD_COST_SITES];
GmodCostFast gmod_cost_fast;

GmodCostSite *gmod_cost_site(lua_State *L, int nargs, int *hit)
{
  return gmod_cost_findsite(L->top - nargs - 1, nargs, hit);
}

void gmod_cost_callended(uint32_t head) { hooks.ended(head); }

void gmod_cost_siteset(GmodCostSite *s, lua_State *L, int nargs)
{
  cTValue *o = L->top - nargs - 1;
  s->fn = o->u64;
  s->arg = gmod_cost_sitearg(o, nargs);
  s->pc = mref(funcV(o)->c.pc, void);
  s->line = gmod_cost_siteline(funcV(o));
  s->sid = isluafunc(funcV(o)) ? proto_chunkname(funcproto(funcV(o)))->sid : 0;
}

int gmod_cost_callid(lua_State *L, int nargs, GmodCostId *c)
{
  cTValue *o = L->top - nargs - 1;
  const GCfunc *fn;
  if (!tvisfunc(o)) return 0;
  fn = funcV(o);
  c->slot = (char *)o - (char *)tvref(L->stack);
  if (isluafunc(fn)) {
    GCproto *pt = funcproto(fn);
    c->sid = proto_chunkname(pt)->sid;
    c->line = (int32_t)pt->firstline;
    c->cfunc = NULL;
  } else {
    c->sid = 0;
    c->line = 0;
    c->cfunc = (const void *)(uintptr_t)fn->c.f;
  }
  c->event = 0;
  c->udtype = -1;
  if (nargs > 0) {
    if (tvisstr(o+1)) {
      if (nargs > 1 && tvistab(o+2)) c->event = strV(o+1)->sid;
    } else if (tvisudata(o+1) && udataV(o+1)->len >= sizeof(void *)+1) {
      c->udtype = ((const uint8_t *)uddata(udataV(o+1)))[sizeof(void *)];
    }
  }
  return 1;
}

/* Describes the function that lua_pcall is about to call. */
void gmod_cost_call(lua_State *L, int nargs, GmodCostCall *c)
{
  cTValue *o = L->top - nargs - 1;
  uint32_t i;
  memset(c, 0, sizeof(*c));
  if (!tvisfunc(o) || !frame_fn(&c->fn, funcV(o))) return;
  for (i = 0; i < COST_FETCHED && !c->keysid; i++)
    if (cost_fetched[(cost_nfetched-1-i) & (COST_FETCHED-1)].fn == o->u64)
      c->keysid = cost_fetched[(cost_nfetched-1-i) & (COST_FETCHED-1)].sid;
  if (nargs > 0 && tvisstr(o+1)) frame_str(&c->fn, strV(o+1));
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

#define COST_HELDBY	"held by "

/* "held by <name>", cut off at the buffer's end. */
static void name_heldby(char *out, size_t size, const char *name)
{
  size_t len = strlen(name);
  if (len > size - sizeof(COST_HELDBY)) len = size - sizeof(COST_HELDBY);
  memcpy(out, COST_HELDBY, sizeof(COST_HELDBY)-1);
  memcpy(out + sizeof(COST_HELDBY)-1, name, len);
  out[sizeof(COST_HELDBY)-1 + len] = '\0';
}

static void names_tab(const GCtab *t, const char *lib, GmodCostNameFn fn, void *ctx)
{
  Node *node = noderef(t->node);
  MSize i;
  for (i = 0; i <= t->hmask; i++)
    if (tvisstr(&node[i].key) && tvisfunc(&node[i].val) &&
	fn_isc(funcV(&node[i].val)))
      fn(ctx, lib, strVdata(&node[i].key), funcV(&node[i].val)->c.f);
}

/* The C functions that the Lua function lib.key (lib NULL: key alone) holds in
** upvalues, as an addon's function holds the one whose place it took. Such a
** function may have no name of its own any more; it is named after the
** function that holds it, and the name says so. Returns the upvalues it
** looked at.
*/
static int names_held(const GCfunc *f, const char *lib, const char *key, GmodCostNameFn fn, void *ctx)
{
  char by[96];
  MSize j;
  for (j = 0; j < f->l.nupvalues; j++) {
    cTValue *v = uvval(&gcref(f->l.uvptr[j])->uv);
    if (!tvisfunc(v) || !fn_isc(funcV(v))) continue;
    name_heldby(by, sizeof(by), lib ? lib : key);
    if (lib) fn(ctx, by, key, funcV(v)->c.f);
    else fn(ctx, NULL, by, funcV(v)->c.f);
  }
  return f->l.nupvalues;
}

/* Names every C function of the global table, its libraries and the
** metatables. After all of those come the ones their Lua functions hold: a
** name of a function's own comes first for whoever keeps the first name.
**
** An upvalue is memory that no cache has, and a server's functions have many
** thousands of them. So one call looks at COST_HELD of them and the next goes
** on where this one ended; a state with fewer is looked through every time.
** Until its turn has come, a function that is only held has no name here.
*/
void gmod_cost_names(lua_State *L, GmodCostNameFn fn, void *ctx)
{
  global_State *g = G(L);
  CostMap *m = map_get(g);
  const GCtab *top[2];
  int32_t left = COST_HELD;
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
  if (!m) return;  /* The place to go on at is kept with an attached state. */
  /* The tables may have changed since the place was kept: it is checked
  ** against their sizes, and a function that moved waits for the next round.
  */
  for (; m->held.top < 2; m->held.top++, m->held.node = m->held.sub = 0) {
    const GCtab *t = top[m->held.top];
    const Node *node = noderef(t->node);
    for (; m->held.node <= t->hmask; m->held.node++, m->held.sub = 0) {
      const Node *n = &node[m->held.node];
      if (left <= 0) return;
      if (!tvisstr(&n->key)) continue;
      if (tvisfunc(&n->val)) {
	if (isluafunc(funcV(&n->val)))
	  left -= names_held(funcV(&n->val), NULL, strVdata(&n->key), fn, ctx);
      } else if (tvistab(&n->val) && tabV(&n->val) != top[0] &&
		 tabV(&n->val)->hmask < 4096) {
	const GCtab *lib = tabV(&n->val);
	const Node *libnode = noderef(lib->node);
	for (; m->held.sub <= lib->hmask; m->held.sub++) {
	  const Node *e = &libnode[m->held.sub];
	  if (left <= 0) return;
	  if (tvisstr(&e->key) && tvisfunc(&e->val) && isluafunc(funcV(&e->val)))
	    left -= names_held(funcV(&e->val), strVdata(&n->key),
			       strVdata(&e->key), fn, ctx);
	}
      }
    }
  }
  m->held.top = 0;
}

/* -- On and off ----------------------------------------------------------- */

void gmod_cost_start(const GmodCostHooks *h)
{
  uint32_t i;
  hooks = *h;
  cost_tid = __readgsdword(0x48);
  cost_tail = gmod_cost_head;
  cost_nalloc = 0;
  cost_allocstep = cost_allocleft = GMOD_COST_ALLOC;
  cost_allocated = 0;
  cost_asmsize = 0;
  for (i = 0; i < BC__MAX+GG_NUM_ASMFF; i++)
    if (lj_bc_ofs[i] > cost_asmsize) cost_asmsize = lj_bc_ofs[i];
  gmod_cost_entry = NULL;
  memset(&gmod_cost_ctl, 0, sizeof(gmod_cost_ctl));
  memset(cost_fetched, 0, sizeof(cost_fetched));
  memset(gmod_cost_sites, 0, sizeof(gmod_cost_sites));
  memset(&gmod_cost_fast, 0, sizeof(gmod_cost_fast));
  gmod_cost_fast.untiltimed = 1;
  gmod_cost_exact = 1;
  gmod_cost_on = 1;
}

/* The caller has stopped its timer. */
void gmod_cost_stop(void)
{
  int i;
  while (gmod_cost_ctl.sending) _mm_pause();  /* The last APC. */
  gmod_cost_on = 0;
  for (i = 0; i < COST_STATES; i++)
    if (cost_map[i].g) cost_detach(cost_map[i].g);
}

#endif
