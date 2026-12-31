// The module's side of the VM swap (lua_vm=1, docs/luajit-swap.md): arms luavm.h's
// install for the moment lua_shared.dll loads, and gives the rest of the module what it
// needs to know about the new VM. Kept apart from gthruster64_dll.cpp because LuaJIT's
// headers and the module's own Lua declarations do not belong in one file.
#include "luavm.h"
#include "luacost.h"
#include "luac_compiled.h"
#include "obj/luajit/src/lj_gmodapi.h"
#include <intrin.h>
#include <atomic>

extern "C" void PcallPre(lua_State* L);   // gthruster64_dll.cpp: game-thread work

static std::atomic<bool> g_pre{true};
static std::atomic<void (*)(bool begins)> g_callObserver{nullptr};

// One call of the engine into Lua, told to whoever records (NewVmObserveCalls).
struct ObservedCall
{
    ObservedCall() : observer_(g_callObserver.load(std::memory_order_acquire)) { if (observer_) observer_(true); }
    ~ObservedCall() { if (observer_) observer_(false); }
    ObservedCall(const ObservedCall&) = delete;
    ObservedCall& operator=(const ObservedCall&) = delete;

private:
    void (*const observer_)(bool begins);
};

// lua_shared's lua_pcall export lands here under the new VM: the game-thread hook that
// the stock VM gets through a patched first instruction (PcallEntry, thunk.asm).
static int NewVmPcall(lua_State* L, int nargs, int nresults, int errfunc)
{
    if (g_pre.load(std::memory_order_relaxed)) PcallPre(L);
    return lua_pcall(L, nargs, nresults, errfunc);
}

// In place of it and of other exports while the Lua cost recorder runs.
static int CostPcall(lua_State* L, int nargs, int nresults, int errfunc)
{
    if (g_pre.load(std::memory_order_relaxed)) PcallPre(L);
    const ObservedCall observed;
    return luacost::Pcall(L, nargs, nresults, errfunc, _AddressOfReturnAddress());
}
static void RouteForCost(bool on)
{
    luavm::Redirect("lua_pcall", on ? reinterpret_cast<void*>(&CostPcall) : reinterpret_cast<void*>(&NewVmPcall));
    luavm::Redirect("lua_call", on ? reinterpret_cast<void*>(&luacost::Call) : reinterpret_cast<void*>(&lua_call));
    luavm::Redirect("lua_gettable", on ? reinterpret_cast<void*>(&gmod_cost_gettable) : reinterpret_cast<void*>(&lua_gettable));
    luavm::Redirect("lua_getfield", on ? reinterpret_cast<void*>(&gmod_cost_getfield) : reinterpret_cast<void*>(&lua_getfield));
    luavm::Redirect("lua_rawget", on ? reinterpret_cast<void*>(&gmod_cost_rawget) : reinterpret_cast<void*>(&lua_rawget));
}

// Called from DllMain. False when the swap cannot go in for this process (why says it).
extern "C" bool NewVmArm(void (*report)(bool ok, const char* why), char* why, size_t n)
{
    luavm::g_pcallTo = reinterpret_cast<void*>(&NewVmPcall);
    luacost::g_route = RouteForCost;
    return luavm::ArmOnLoad(report, why, n);
}

extern "C" void NewVmObserveCalls(void (*observer)(bool begins)) { g_callObserver.store(observer, std::memory_order_release); }
extern "C" bool NewVmOn() { return luavm::g_on; }
extern "C" bool NewVmElsewhere(HMODULE lua) { return luavm::SwappedElsewhere(lua); }
extern "C" void NewVmPcallHook(bool on) { g_pre = on; }
extern "C" int NewVmHookFlags(lua_State* L) { return gmod_hookflags(L); }
extern "C" const char* NewVmVersion() { return LUAJIT_VERSION; }
extern "C" lua_State* NewVmMainThread(lua_State* L) { return gmod_mainthread(L); }

// ---- Step 5: the module's GC and JIT reports, read from the VM itself (newvm.h) ----
#include "newvm.h"
#include "obj/luajit/src/lj_gmodapi.h"

static_assert(int(NvAtomic) == int(GMOD_GCT_ATOMIC) && int(NvSeparate) == int(GMOD_GCT_SEPARATE) && int(NvStrResize) == int(GMOD_GCT_STRRESIZE) &&
              int(NvPhases) == int(GMOD_GCT__MAX), "phase numbers");

static void (*g_onAbort)(const NvAbort*);
static void OnAbort(const GmodJitAbort* a)
{
    NvAbort e{ a->pc, a->chunk, a->line, a->op, a->reason, a->val };
    if (auto fn = g_onAbort) fn(&e);
}

extern "C" void NewVmGcTimer(void (*fn)(lua_State*, int, uint64_t)) { gmod_set_gctimer(fn); }
static void (*g_onLongStep)(lua_State*, const NvLongStep*);
static void OnLongStep(lua_State* L, const GmodGcSlow* s)
{
    const NvLongStep step{ s->ticks, s->cpu, s->sysfreeticks, s->sysfrees, s->heap, s->freed, s->from, s->to };
    g_onLongStep(L, &step);
}
extern "C" void NewVmGcLongStep(void (*fn)(lua_State*, const NvLongStep*), uint64_t minTicks)
{
    g_onLongStep = fn;
    gmod_set_gcslow(OnLongStep, minTicks);
}
extern "C" void NewVmJitAbort(void (*fn)(const NvAbort*)) { g_onAbort = fn; gmod_set_jitabort(fn ? OnAbort : nullptr); }
extern "C" void NewVmUdMove(bool on) { gmod_set_udmove(on); }
extern "C" void NewVmGcPace(bool on, double ticksPerMs) { gmod_set_gcpace(on, ticksPerMs); }
extern "C" void NewVmGcFrame() { gmod_gcframe(); }
extern "C" void NewVmGcOffSet(lua_State* L) { gmod_gcoff_state(L); }
extern "C" lua_State* NewVmGcOffGet() { return gmod_gcoff_getstate(); }
extern "C" int NewVmGcOffReady(lua_State* L) { return gmod_gcoff_ready(L); }
extern "C" int NewVmGcOffStep(lua_State* L) { return gmod_gcoff_step(L); }
extern "C" void NewVmPairsOrder(bool on) { gmod_set_pairsorder(on); }
extern "C" void NewVmJitCov(bool on, bool manyTargets) { gmod_set_jitcov(!on ? 0 : manyTargets ? GMOD_JC_ALL : GMOD_JC_ALL & ~GMOD_JC_MANYCALL); }
extern "C" void NewVmTypeChecks(bool on) { gmod_set_typecheck(on ? luavm::TypeCheck : nullptr); }
extern "C" void NewVmEntityCalls(bool on) { gmod_set_objectcall(on ? luac::compiled::ObjectCall : nullptr); }

static NvJitCounts g_jc;   // game thread (the recorder runs there)
static_assert(GMOD_CSTOP__MAX <= 4, "C stop reasons");
static void OnJitEvent(const GmodJitEvent* e)
{
    switch (e->kind)
    {
    case GMOD_JE_TRACE: g_jc.traces++; break;
    case GMOD_JE_ABORT: g_jc.aborts++; break;
    case GMOD_JE_STITCH: g_jc.stitches++; if (e->aux) g_jc.stitchesMm++; break;
    case GMOD_JE_CSTOP: if (e->reason >= 0 && e->reason < GMOD_CSTOP__MAX) g_jc.cstops[e->reason]++; break;
    case GMOD_JE_TYPECHECK: g_jc.typeChecks++; break;
    case GMOD_JE_OBJECTCALL: g_jc.objectCalls++; break;
    case GMOD_JE_MANYCALL: g_jc.manyCalls++; break;
    }
}
extern "C" void NewVmJitEvents(bool on) { gmod_set_jitevent(on ? OnJitEvent : nullptr); }
extern "C" void NewVmJitCounts(NvJitCounts* c) { *c = g_jc; g_jc = {}; }

extern "C" void NewVmGcState(lua_State* L, NvGc* s, bool weak)
{
    GmodGcState g;
    gmod_gcstate(L, &g, weak);
    *s = { g.total, g.strnum, g.pause, g.stepmul, g.udmoved, g.udback, g.weak, g.weakslots, { g.weakbig[0], g.weakbig[1], g.weakbig[2] }, g.cycles, g.held, g.work, g.offwork, g.rate };
}

extern "C" void NewVmJitState(lua_State* L, NvJit* s)
{
    GmodJitState j;
    gmod_jitstate(L, &j);
    *s = { j.on != 0, j.alive, j.hotloop, j.maxtrace, j.maxmcode, j.flushes };
}

extern "C" void NewVmUdataWalk(lua_State* L, void (*fn)(void*, const void*), void* ctx) { gmod_udata_walk(L, fn, ctx); }
extern "C" bool NewVmMtHasGc(lua_State* L, const void* mt) { return gmod_mt_hasgc(L, mt) != 0; }
