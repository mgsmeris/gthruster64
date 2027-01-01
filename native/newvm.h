// What gthruster64_dll.cpp reads from the new VM through newvm.cpp (docs/luajit-swap.md,
// step 5). Plain types, so the module needs none of LuaJIT's headers; newvm.cpp copies
// them from lj_gmodapi.h. Every function here runs on the game thread only.
#pragma once
#include <cstdint>

struct lua_State;

struct NvGc
{
    uint64_t total;                 // bytes allocated
    uint32_t strnum;                // interned strings
    int pause, stepmul;
    uint64_t udmoved, udback;       // userdata moved off the finalizer walk, and back
    uint64_t weak, weakslots;       // weak tables on the GC's list (valid after atomic)
    uint64_t weakbig[3];
    uint32_t cycles, held;          // collections finished; paced steps put off to a later frame
    uint64_t work, offwork;         // collector work so far in cost units; of it, done by the worker
    uint32_t rate;                  // pacing: work units per allocated byte times 256 (stock 512), 0 = not paced
};

struct NvJit
{
    bool on;
    uint32_t alive;                 // live traces
    int hotloop, maxtrace, maxmcode;
    uint32_t flushes;               // full trace flushes that dropped traces
};

struct NvAbort
{
    const void* pc;                 // bytecode position
    const char* chunk;              // valid during the call only
    int line, op, reason;
    int val;                        // new penalty; 0 = blacklisted
};

// Recorder events counted for the JIT report (diag_jit), since the last read.
struct NvJitCounts
{
    uint32_t traces, aborts;        // compiled, aborted
    uint32_t stitches, stitchesMm;  // traces ended to stitch around a C call; of these, C metamethods
    uint32_t cstops[4];             // C calls that ended a trace: multres next, metamethod/C, special, base-frame tail call
    uint32_t typeChecks;            // calls to the game's type checks recorded as their result (jit_type_checks)
    uint32_t objectCalls;           // calls to the game's entity and vector functions recorded without leaving the trace (jit_entity_calls)
    uint32_t manyCalls;             // traces ended at a call site with many targets (jit_many_targets)
};

// GC phases reported to the timer, in the order the atomic phase runs them.
// NvStep and NvFullGc are whole collector calls; NvPropagate..NvFinalize are the parts of a step.
enum { NvAtomic, NvRemark, NvRoots, NvGrayAgain, NvSeparate, NvMmudata, NvClearWeak, NvStrResize,
       NvStep, NvFullGc, NvPropagate, NvSweepStr, NvSweep, NvFinalize, NvPhases };

// A collector step that took long: GmodGcSlow (lj_gmodapi.h).
struct NvLongStep
{
    uint64_t ticks, cpu;            // from start to end; of it, the thread was running
    uint64_t sysfreeticks, sysfrees;   // of ticks, spent giving blocks back to Windows, and how many
    uint64_t heap, freed;           // bytes: allocated before the step, freed by it
    int from, to;                   // collector states before and after
};

extern "C" void NewVmGcLongStep(void (*fn)(lua_State* L, const NvLongStep* s), uint64_t minTicks);   // needs NewVmGcTimer too
extern "C" void NewVmGcTimer(void (*fn)(lua_State* L, int phase, uint64_t ticks));
extern "C" void NewVmJitAbort(void (*fn)(const NvAbort* a));
extern "C" void NewVmUdMove(bool on);
extern "C" void NewVmGcPace(bool on, double ticksPerMs);   // gc_pacing (lj_gmod.h)
extern "C" void NewVmGcFrame();                // once per frame, with gc_pacing
// gc_worker (gcworker.h, lj_gmodapi.h). NewVmGcOffStep is the one function here that runs on
// another thread, while the game thread sleeps and has handed the state over.
extern "C" void NewVmGcOffSet(lua_State* L);
extern "C" lua_State* NewVmGcOffGet();
extern "C" int NewVmGcOffReady(lua_State* L);
extern "C" int NewVmGcOffStep(lua_State* L);
extern "C" void NewVmPairsOrder(bool on);      // lua_pairs_order (lj_gmod.h); before any Lua state
extern "C" void NewVmJitCov(bool on, bool manyTargets);   // jit_coverage and with it jit_many_targets (lj_gmod.h, gmod_jitcov); before any Lua state
extern "C" void NewVmTypeChecks(bool on);      // jit_type_checks (luavm.h, TypeCheck); off until called; before any Lua state
extern "C" void NewVmEntityCalls(bool on);     // jit_entity_calls (luac_compiled.h); off until called; before any Lua state
extern "C" void NewVmJitEvents(bool on);       // count recorder events for NewVmJitCounts
extern "C" void NewVmJitCounts(NvJitCounts* c);   // and reset them
extern "C" void NewVmGcState(lua_State* L, NvGc* s, bool weak);   // weak: walk the weak-table list too
// Any thread: while what Lua costs is recorded, `observer` is called right before (true) and after (false) every lua_pcall of the
// engine, on the calling thread. Null: nobody asks.
extern "C" void NewVmObserveCalls(void (*observer)(bool begins));
extern "C" void NewVmJitState(lua_State* L, NvJit* s);
extern "C" void NewVmUdataWalk(lua_State* L, void (*fn)(void* ctx, const void* mt), void* ctx);
extern "C" bool NewVmMtHasGc(lua_State* L, const void* mt);
