// More workers for the engine's job pool (vstdlib g_pThreadPool).
//
// CThreadPool::Start (rva 7B80) caps an automatic worker count at 3 (7BE0-7BF2); this
// machine reports 16 logical processors and runs 3 workers. Stop (rva 8180) flushes the
// shared job queue, so the pool is never stopped. Start, called again on the running pool,
// only appends threads: it adds nThreads new workers after the existing ones (reference
// vstdlib/jobthread.cpp, confirmed in the disassembly: m_Threads at +138h/+148h, idle
// count +130h, job count +1B4h, exec-on-pool-threads-only flag +1B8h). That is how the
// pool grows here, on the game thread, while it is idle.
#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>

namespace jobpool
{
constexpr size_t RvaStart = 0x7B80, RvaJobCount = 0x85B0, RvaNumThreads = 0x85C0, RvaNumIdle = 0x85D0;
constexpr size_t OffThreadOnly = 0x1B8;
inline const unsigned char StartCode[] = { 0x4C, 0x89, 0x44, 0x24, 0x18, 0x53, 0x55, 0x56, 0x41, 0x54, 0x48, 0x81, 0xEC, 0x48, 0x01, 0x00, 0x00,
                                           0x0F, 0xB6, 0x82, 0x14, 0x01, 0x00, 0x00 };

// ThreadPoolStartParams_t as the build lays it out (x64): flags byte at +114h.
struct StartParams
{
    int nThreads, nThreadsMax, fDistribute, nStackSize, iThreadPriority;
    int iAffinityTable[64];
    unsigned char flags;          // bit 0 IO threads, 1 use affinity table, 2 exec on pool threads only
    unsigned char pad[3];
};
static_assert(offsetof(StartParams, flags) == 0x114, "start parameter layout");

using StartFn = bool (*)(void* pool, const StartParams* params, const char* name);
using IntFn = int (*)(void* pool);

struct Pool { void* pool; StartFn start; IntFn jobs, threads, idle; };

inline int SlotOf(void* obj, const void* fn)
{
    void** vt = *static_cast<void***>(obj);
    for (int i = 0; i < 64; i++) if (vt[i] == fn) return i;
    return -1;
}

// nullptr when the pool is the known build, else why not.
inline const char* Resolve(unsigned char* vs, void* pool, Pool& p)
{
    if (!vs || !pool) return "no thread pool";
    if (memcmp(vs + RvaStart, StartCode, sizeof StartCode)) return "Start differs from the known build";
    void** vt = *static_cast<void***>(pool);
    int s = SlotOf(pool, vs + RvaStart), j = SlotOf(pool, vs + RvaJobCount), t = SlotOf(pool, vs + RvaNumThreads), i = SlotOf(pool, vs + RvaNumIdle);
    if (s < 0 || j < 0 || t < 0 || i < 0) return "pool vtable differs from the known build";
    p = { pool, reinterpret_cast<StartFn>(vt[s]), reinterpret_cast<IntFn>(vt[j]), reinterpret_cast<IntFn>(vt[t]), reinterpret_cast<IntFn>(vt[i]) };
    return nullptr;
}

// Physical cores, counted from the processor topology.
inline int Cores()
{
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (!len) return 0;
    auto buf = static_cast<unsigned char*>(HeapAlloc(GetProcessHeap(), 0, len));
    int n = 0;
    if (buf && GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf), &len))
        for (DWORD off = 0; off < len; off += reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf + off)->Size) n++;
    if (buf) HeapFree(GetProcessHeap(), 0, buf);
    return n;
}

// Workers wanted: one per core, minus the game thread and the render thread.
inline int Wanted(int cores) { return cores - 2 < 3 ? 3 : (cores - 2 > 64 ? 64 : cores - 2); }

enum Result { Grown, AlreadyEnough, Busy, Failed };

// Game thread. Adds workers up to the wanted count when the pool has no queued job and
// every worker is idle; otherwise returns Busy and the caller tries again later.
inline Result Grow(const Pool& p, int wanted, int& before, int& after)
{
    before = after = p.threads(p.pool);
    if (before >= wanted) return AlreadyEnough;
    if (p.jobs(p.pool) != 0 || p.idle(p.pool) != before) return Busy;
    StartParams sp{};
    sp.nThreads = wanted - before;
    sp.nThreadsMax = -1;
    sp.fDistribute = 2;           // TRS_NONE: distribute, as computation pools do
    sp.nStackSize = -1;
    sp.iThreadPriority = -32768;  // SHRT_MIN: the calling thread's priority, as at engine start
    sp.flags = *(static_cast<unsigned char*>(p.pool) + OffThreadOnly) ? 4 : 0;
    if (!p.start(p.pool, &sp, nullptr)) return Failed;
    after = p.threads(p.pool);
    return after > before ? Grown : Failed;
}
}
