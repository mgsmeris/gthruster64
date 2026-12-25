// Offline test of the in-process profiler (profiler.h):
//  1. a worker thread runs a known call chain (Outer -> Middle -> Inner, all noinline); samples of
//     it unwind through all three functions
//  2. the sampler needs no lock the target could hold: the worker holds the process heap lock and
//     the loader lock while it is sampled, and sampling still completes (a sampler that took
//     either lock would hang here; the watchdog fails the test)
//  3. the module's path: the shared block and wake event, a reader's request, samples in the ring
//     with the role and thread id, and the sampler stops when asked
//  4. the cost of one sample: time the target is suspended, and the whole sample
//   profilertest.exe
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <atomic>
#include "profiler.h"

static std::atomic<int> g_phase{ 0 };      // 0 run, 1 take the locks, 2 locks held, 3 release, 4 stop
static int g_expect;                       // the phase the chain runs in (worker thread only)
static volatile uint64_t g_sink;
static volatile DWORD g_workerTid;

extern "C" __declspec(noinline) void Inner(int k)
{
    for (;;)
    {
        for (int i = 0; i < 1000; i++) g_sink = g_sink * 6364136223846793005ull + uint64_t(i ^ k);
        if (g_phase.load(std::memory_order_relaxed) != g_expect) return;
    }
}
extern "C" __declspec(noinline) void Middle(int k) { volatile char pad[256]; pad[k & 255] = char(k); Inner(k + pad[k & 255]); g_sink += pad[3]; }
extern "C" __declspec(noinline) void Outer(int k) { volatile char pad[512]; pad[k & 511] = char(k); Middle(k + pad[k & 511]); g_sink += pad[7]; }

using LockFn = LONG(NTAPI*)(ULONG, ULONG*, ULONG_PTR*);
using UnlockFn = LONG(NTAPI*)(ULONG, ULONG_PTR);

static DWORD WINAPI Worker(LPVOID)
{
    auto lockLoader = reinterpret_cast<LockFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrLockLoaderLock"));
    auto unlockLoader = reinterpret_cast<UnlockFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrUnlockLoaderLock"));
    g_workerTid = GetCurrentThreadId();
    for (;;)
    {
        int p = g_phase.load();
        if (p == 4) return 0;
        if (p == 1)
        {
            // hold the heap and loader locks while the sampler works on this thread
            HeapLock(GetProcessHeap());
            ULONG_PTR cookie = 0; ULONG state = 0;
            if (lockLoader) lockLoader(0, &state, &cookie);
            g_expect = 2;
            g_phase = 2;
            Outer(2);                          // until the phase changes (to 3)
            if (unlockLoader) unlockLoader(0, cookie);
            HeapUnlock(GetProcessHeap());
            g_phase = 0;
            continue;
        }
        g_expect = p;
        Outer(p);
    }
}

struct Range { uint64_t lo, hi; };
static Range Bounds(void* fn)
{
    DWORD64 base = 0;
    auto* fe = RtlLookupFunctionEntry(DWORD64(fn), &base, nullptr);
    if (!fe) return { DWORD64(fn), DWORD64(fn) + 0x80 };   // a leaf without unwind information (Inner)
    return { base + fe->BeginAddress, base + fe->EndAddress };
}
static bool In(uint64_t pc, Range r) { return pc >= r.lo && pc < r.hi; }

// As the fault log sees it (LogFault): faults that no guarded read announced.
static std::atomic<int> g_unannounced{ 0 };
static LONG CALLBACK CountFault(EXCEPTION_POINTERS* info)
{
    if (info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && !profiler::detail::t_guardedRead) g_unannounced++;
    return EXCEPTION_CONTINUE_SEARCH;
}

static int fails;
static void Check(bool ok, const char* what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) fails++; }

// sampling job for the locked phase, on its own thread so a hang is caught by the watchdog
struct LockedJob { profiler::Target* t; profiler::CopyBuffer* buf; HANDLE go, done; int samples, chains; };
static DWORD WINAPI SampleLocked(LPVOID p)
{
    auto* j = static_cast<LockedJob*>(p);
    WaitForSingleObject(j->go, INFINITE);
    Range inner = Bounds(reinterpret_cast<void*>(&Inner)), middle = Bounds(reinterpret_cast<void*>(&Middle)), outer = Bounds(reinterpret_cast<void*>(&Outer));
    uint64_t pcs[profiler::MaxFrames];
    for (int i = 0; i < 300; i++)
    {
        bool truncated;
        int d = profiler::SampleOnce(*j->t, *j->buf, pcs, profiler::MaxFrames, &truncated);
        if (d <= 0) continue;
        j->samples++;
        bool a = false, b = false, c = false;
        for (int k = 0; k < d; k++) { a |= In(pcs[k], inner); b |= In(pcs[k], middle); c |= In(pcs[k], outer); }
        if (a && b && c) j->chains++;
        Sleep(0);
    }
    SetEvent(j->done);     // not the thread's exit: that needs the loader lock the worker holds
    return 0;
}

int main()
{
    Range inner = Bounds(reinterpret_cast<void*>(&Inner)), middle = Bounds(reinterpret_cast<void*>(&Middle)), outer = Bounds(reinterpret_cast<void*>(&Outer));
    HANDLE w = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
    while (!g_workerTid) Sleep(1);
    Sleep(20);

    profiler::Target t;
    profiler::CopyBuffer buf;
    Check(t.Open(g_workerTid) && t.stackHi > t.stackLo, "target opened, stack bounds from its TEB");
    Check(buf.Init(), "copy buffer with a no-access page after it");

    // ---- 1: unwinds through the known chain, leaf first and in call order
    {
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        int samples = 0, chains = 0, ordered = 0, leafInner = 0;
        int64_t susp = 0, total = 0, maxSusp = 0;
        uint64_t pcs[profiler::MaxFrames];
        for (int i = 0; i < 1000; i++)
        {
            bool truncated;
            profiler::Cost cost;
            int d = profiler::SampleOnce(t, buf, pcs, profiler::MaxFrames, &truncated, &cost);
            if (d <= 0) continue;
            samples++;
            susp += cost.suspended; total += cost.total; if (cost.suspended > maxSusp) maxSusp = cost.suspended;
            int ii = -1, mi = -1, oi = -1;
            for (int k = 0; k < d; k++)
            {
                if (ii < 0 && In(pcs[k], inner)) ii = k;
                if (mi < 0 && In(pcs[k], middle)) mi = k;
                if (oi < 0 && In(pcs[k], outer)) oi = k;
            }
            if (ii >= 0 && mi >= 0 && oi >= 0) { chains++; if (ii < mi && mi < oi) ordered++; }
            if (In(pcs[0], inner)) leafInner++;
            Sleep(0);
        }
        char line[200];
        snprintf(line, sizeof line, "%d of %d samples unwind through Inner, Middle and Outer", chains, samples);
        Check(samples >= 990 && chains >= samples * 95 / 100, line);
        Check(ordered == chains, "the chain is leaf first: Inner below Middle below Outer");
        snprintf(line, sizeof line, "the leaf is Inner in %d samples (it spins there)", leafInner);
        Check(leafInner >= samples * 80 / 100, line);
        double us = 1e6 / double(fq.QuadPart);
        printf("  cost per sample: target suspended %.1f us avg (%.1f us max), whole sample %.1f us avg\n",
            susp * us / samples, maxSusp * us, total * us / samples);
        Check(susp * us / samples < 200.0, "the target is suspended for well under a millisecond per sample");
    }

    // ---- 2: no lock the target could hold. The sampling thread is made before the worker
    // takes the loader lock (a new thread needs it to start).
    {
        LockedJob job{ &t, &buf, CreateEventW(nullptr, TRUE, FALSE, nullptr), CreateEventW(nullptr, TRUE, FALSE, nullptr), 0, 0 };
        HANDLE s = CreateThread(nullptr, 0, SampleLocked, &job, 0, nullptr);
        Sleep(20);
        g_phase = 1;
        while (g_phase.load() != 2) Sleep(1);
        SetEvent(job.go);
        DWORD r = s ? WaitForSingleObject(job.done, 10000) : WAIT_FAILED;
        g_phase = 3;
        while (g_phase.load() != 0) Sleep(1);
        char line[200];
        snprintf(line, sizeof line, "sampled while the target held the heap and loader locks (%d samples, %d through the chain)", job.samples, job.chains);
        Check(r == WAIT_OBJECT_0 && job.samples >= 290 && job.chains >= job.samples * 90 / 100, line);
        if (r != WAIT_OBJECT_0) { printf("profilertest: FAIL (the sampler hung on a lock)\n"); fflush(stdout); TerminateProcess(GetCurrentProcess(), 1); }
        if (s) CloseHandle(s);
    }

    // ---- 3: the module's path through shared memory
    {
        Check(profiler::Open(), "block, wake event and sampler thread created");
        wchar_t name[64];
        profiler::BlockName(name, 64, GetCurrentProcessId());
        HANDLE m = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name);
        auto* b = m ? static_cast<profiler::Block*>(MapViewOfFile(m, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(profiler::Block))) : nullptr;
        Check(b && b->header.magic == profiler::Magic && b->header.version == profiler::Version && b->header.processId == GetCurrentProcessId() &&
              b->header.sampleCapacity == profiler::SampleCapacity && b->header.maxFrames == profiler::MaxFrames, "a reader opens the block: magic, version, capacities");
        profiler::WakeName(name, 64, GetCurrentProcessId());
        HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
        Check(ev != nullptr, "a reader opens the wake event");
        if (b && ev)
        {
            Sleep(50);
            Check(b->header.active == 0 && b->header.sampleCount == 0, "idle until asked: no samples, sampler waiting");
            profiler::g_gameTid = g_workerTid;   // the module: SetGameThread on the game thread
            b->header.keepAliveMs = int64_t(GetTickCount64());
            b->header.request = 1;
            SetEvent(ev);
            for (int i = 0; i < 40; i++) { Sleep(10); b->header.keepAliveMs = int64_t(GetTickCount64()); }
            b->header.request = 0;
            for (int i = 0; i < 100 && b->header.active; i++) Sleep(5);
            int64_t n = b->header.sampleCount;
            int good = 0, roles = 0;
            for (int64_t i = 0; i < n && i < profiler::SampleCapacity; i++)
            {
                const profiler::Sample& s = b->samples[i];
                if (s.seq != i) continue;
                if (s.role == profiler::RoleGame && s.tid == g_workerTid) roles++;
                bool a = false, bb = false, c = false;
                for (uint32_t k = 0; k < s.depth && k < profiler::MaxFrames; k++) { a |= In(s.pc[k], inner); bb |= In(s.pc[k], middle); c |= In(s.pc[k], outer); }
                if (a && bb && c) good++;
            }
            char line[200];
            snprintf(line, sizeof line, "%lld samples in 400 ms at ~1 kHz, %d with the chain", (long long)n, good);
            Check(n >= 150 && n <= 600 && good >= n * 90 / 100 && roles == n, line);
            Check(b->header.active == 0 && b->header.gameTid == g_workerTid, "the sampler stopped when asked; it reports the thread it sampled");
            int64_t before = b->header.sampleCount;
            Sleep(100);
            Check(b->header.sampleCount == before, "no samples while not requested");
            // a reader that stops refreshing its keep-alive stops the sampler too
            b->header.keepAliveMs = int64_t(GetTickCount64());
            b->header.request = 1;
            SetEvent(ev);
            Sleep(50);
            bool ran = b->header.active == 1;
            b->header.keepAliveMs = int64_t(GetTickCount64()) - profiler::KeepAliveMs - 10;
            for (int i = 0; i < 100 && b->header.active; i++) Sleep(5);
            Check(ran && b->header.active == 0, "a reader that stops polling stops the sampler (keep-alive)");
            b->header.request = 0;
            LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
            double us = 1e6 / double(fq.QuadPart);
            printf("  module sampler: %lld samples, suspended %.1f us avg, whole sample %.1f us avg\n",
                (long long)b->header.samplesTaken, b->header.suspendedTicks * us / (b->header.samplesTaken ? b->header.samplesTaken : 1),
                b->header.workTicks * us / (b->header.samplesTaken ? b->header.samplesTaken : 1));
        }
    }

    g_phase = 4;
    WaitForSingleObject(w, 2000);
    // A module the game unloads while its stack is walked: its unwind table can no longer be read.
    // Same entries as ntdll finds before that, no crash after it, and modules still load.
    {
        HMODULE m = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto base = reinterpret_cast<uint8_t*>(m);
        auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
        auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        auto table = reinterpret_cast<RUNTIME_FUNCTION*>(base + dir.VirtualAddress);
        const DWORD count = dir.Size / sizeof *table;
        int differ = 0, looked = 0;
        for (DWORD rva = nt->OptionalHeader.BaseOfCode; rva < nt->OptionalHeader.BaseOfCode + nt->OptionalHeader.SizeOfCode; rva += 61, looked++)
        {
            DWORD64 b = 0; uint64_t b2 = 0; RUNTIME_FUNCTION f;
            auto* fe = RtlLookupFunctionEntry(DWORD64(base) + rva, &b, nullptr);
            bool found = profiler::FindFunction(uint64_t(base) + rva, b2, f);
            if (found != (fe != nullptr) || (fe && (b != b2 || memcmp(fe, &f, sizeof f)))) differ++;
        }
        printf("  %d addresses of dbghelp looked up, %d differ from ntdll\n", looked, differ);
        Check(looked > 1000 && !differ, "unwind entries: the same as ntdll's");

        const uint64_t pc = uint64_t(base) + table[count / 2].BeginAddress;
        alignas(16) uint8_t stack[256]{};
        CONTEXT c{}; c.Rip = pc; c.Rsp = 0x10000;
        uint64_t pcs[8]; bool cut = false;
        DWORD old = 0, old2 = 0;
        VirtualProtect(table, dir.Size, PAGE_NOACCESS, &old);
        void* handler = AddVectoredExceptionHandler(1, CountFault);
        int depth = profiler::Unwind(c, stack + sizeof stack, sizeof stack, pcs, 8, &cut);
        RemoveVectoredExceptionHandler(handler);
        VirtualProtect(table, dir.Size, old, &old2);
        Check(g_unannounced == 0 && !profiler::detail::t_guardedRead, "the fault it catches is announced, so the fault log leaves it out");
        Check(depth >= 1 && pcs[0] == pc, "a module whose table cannot be read: the walk ends, no crash");
        FreeLibrary(m);
        uint64_t b = 0; RUNTIME_FUNCTION f;
        if (!GetModuleHandleW(L"dbghelp.dll")) Check(!profiler::FindFunction(pc, b, f), "an unloaded module: no entry");
        HMODULE again = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        Check(again != nullptr, "modules still load afterwards");
    }

    printf(fails ? "profilertest: FAIL (%d)\n" : "profilertest: PASS\n", fails);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), fails ? 1 : 0);   // the sampler thread waits forever
    return fails ? 1 : 0;
}
