// gThruster64 profiler: CPU stacks of the game thread and the render thread, sampled inside
// the game process at about 1 kHz while gthruster64.exe (the companion) records an F10
// benchmark. No ETW session and no administrator rights.
//
//   name:  Local\GThruster64Profile.<game process id>       (shared memory, Block below)
//   wake:  Local\GThruster64ProfileWake.<game process id>   (auto-reset event)
//
// The module creates both. A reader opens the block read-write, writes header.keepAliveMs
// (GetTickCount64) and header.request = 1, then sets the wake event. The sampler thread waits on
// that event and costs nothing until then. It samples while request is 1 and keepAliveMs is
// less than KeepAliveMs old (a reader that died stops it), then waits again. The reader stops it
// with request = 0. The loaded modules are not published: the reader lists them from the pid.
//
// One sample: SuspendThread, GetThreadContext, a copy of up to StackCopy bytes of the stack from
// Rsp, ResumeThread. Nothing else runs while the thread is suspended: no allocation, no logging,
// no lock (the suspended thread could hold the heap, loader or function table lock). The copy is
// unwound afterwards with FindFunction + RtlVirtualUnwind, stack reads rebased onto the
// copy (which ends at a no-access page; a read past it ends the walk). Code without unwind
// information (LuaJIT traces) ends the walk, except for the leaf when it lies in a loaded image
// (syscall stubs, small leaf functions): its return address is at Rsp.
//
// Ring protocol as in telemetry.h: single writer; a record is written, then its seq, then
// sampleCount (release). The C# side mirrors these structs (gthruster64\Profile.cs).
#pragma once
#include <windows.h>
#include <winternl.h>
#include <intrin.h>
#include <cstdint>

namespace profiler
{
constexpr uint32_t Magic = 0x46525047;        // "GPRF"
constexpr uint32_t Version = 1;
constexpr uint32_t SampleCapacity = 8192;     // about 4 s of two threads at 1 kHz
constexpr uint32_t MaxFrames = 64;
constexpr uint32_t StackCopy = 64 * 1024;
constexpr int64_t KeepAliveMs = 3000;
constexpr uint32_t DefaultIntervalUs = 1000;

enum Role : uint32_t { RoleGame = 0, RoleRender = 1 };
enum SampleFlags : uint32_t { FlagTruncated = 1 };   // the walk stopped at code without unwind info or the copy's end

#pragma pack(push, 8)
struct Sample
{
    int64_t seq;                // index of this sample; written last
    int64_t qpc;                // QueryPerformanceCounter just before the thread was suspended
    uint32_t role;              // Role
    uint32_t tid;
    uint32_t depth;             // pcs used; pc[0] is the leaf
    uint32_t flags;             // SampleFlags
    uint64_t pc[MaxFrames];
};

struct Header
{
    uint32_t magic;             // Magic, written last when the block is ready
    uint32_t version;
    uint32_t sampleCapacity, maxFrames;
    int64_t qpcFrequency;
    uint32_t processId;
    uint32_t intervalUs;        // reader: wanted interval (0: DefaultIntervalUs)
    volatile int32_t request;   // reader: 1 = sample, 0 = stop
    volatile int32_t active;    // module: 1 while the sampler runs
    volatile int64_t keepAliveMs;        // reader: GetTickCount64() at its last poll
    volatile uint32_t gameTid, renderTid;  // module: the threads it samples (0: not known)
    volatile int64_t sampleCount;
    // sampler cost, cumulative QPC ticks: threads suspended, and the whole sample (suspend to ring)
    volatile int64_t suspendedTicks, workTicks;
    volatile int64_t samplesTaken, samplesFailed;
};

struct Block
{
    Header header;
    Sample samples[SampleCapacity];
};
#pragma pack(pop)
static_assert(sizeof(Sample) == 544 && sizeof(Header) == 96, "profiler.h layout: change Profile.cs with it");

inline void NameWithPid(wchar_t* out, size_t n, const wchar_t* prefix, uint32_t pid)
{
    size_t i = 0;
    while (*prefix && i + 1 < n) out[i++] = *prefix++;
    wchar_t digits[12]; int d = 0;
    do { digits[d++] = wchar_t(L'0' + pid % 10); pid /= 10; } while (pid && d < 11);
    while (d && i + 1 < n) out[i++] = digits[--d];
    out[i] = 0;
}
inline void BlockName(wchar_t* out, size_t n, uint32_t pid) { NameWithPid(out, n, L"Local\\GThruster64Profile.", pid); }
inline void WakeName(wchar_t* out, size_t n, uint32_t pid) { NameWithPid(out, n, L"Local\\GThruster64ProfileWake.", pid); }

// ---- one thread to sample ------------------------------------------------------------------
struct Target
{
    DWORD tid = 0;
    HANDLE thread = nullptr;
    uint64_t stackLo = 0, stackHi = 0;   // the thread's whole stack reservation

    void Close() { if (thread) CloseHandle(thread); thread = nullptr; tid = 0; stackLo = stackHi = 0; }

    // Opens the thread and reads its stack bounds from its TEB (it runs meanwhile; not suspended).
    bool Open(DWORD id)
    {
        Close();
        if (!id || id == GetCurrentThreadId()) return false;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, id);
        if (!h) return false;
        using QueryFn = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
        static auto query = reinterpret_cast<QueryFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
        struct { LONG exitStatus; void* teb; void* pid; void* tid; ULONG_PTR affinity; LONG prio, basePrio; } tbi{};
        if (!query || query(h, 0 /* ThreadBasicInformation */, &tbi, sizeof tbi, nullptr) < 0 || !tbi.teb) { CloseHandle(h); return false; }
        uint64_t hi = 0, lo = 0;
        __try
        {
            hi = reinterpret_cast<NT_TIB*>(tbi.teb)->StackBase ? uint64_t(reinterpret_cast<NT_TIB*>(tbi.teb)->StackBase) : 0;
            lo = *reinterpret_cast<uint64_t*>(static_cast<char*>(tbi.teb) + 0x1478);   // TEB DeallocationStack (x64)
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { hi = lo = 0; }
        if (!hi || !lo || lo >= hi) { CloseHandle(h); return false; }
        tid = id; thread = h; stackLo = lo; stackHi = hi;
        return true;
    }
};

// Copy buffer: StackCopy bytes followed by a no-access page, so an unwind read past the copy faults
// (caught) instead of reading the live stack.
struct CopyBuffer
{
    uint8_t* base = nullptr;
    bool Init()
    {
        if (base) return true;
        auto* p = static_cast<uint8_t*>(VirtualAlloc(nullptr, StackCopy + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!p) return false;
        DWORD old;
        if (!VirtualProtect(p + StackCopy, 4096, PAGE_NOACCESS, &old)) { VirtualFree(p, 0, MEM_RELEASE); return false; }
        base = p;
        return true;
    }
    uint8_t* end() const { return base + StackCopy; }
};

// The suspended section. It calls only SuspendThread, GetThreadContext, a byte copy (__movsb, no
// library call) and ResumeThread: none of them takes a user-mode lock or allocates. The stack is
// copied only between Rsp and the thread's own stack base, so the copy cannot fault.
// Returns the copied length (0: no stack copied), or -1 when the thread could not be suspended.
inline int CaptureSuspended(HANDLE thread, uint64_t stackLo, uint64_t stackHi, CONTEXT& ctx, uint8_t* copyEnd)
{
    if (SuspendThread(thread) == DWORD(-1)) return -1;
    BOOL got = GetThreadContext(thread, &ctx);      // also waits until the suspension has taken effect
    size_t len = 0;
    if (got && ctx.Rsp >= stackLo && ctx.Rsp < stackHi)
    {
        len = size_t(stackHi - ctx.Rsp);
        if (len > StackCopy) len = StackCopy;
        __movsb(copyEnd - len, reinterpret_cast<const unsigned char*>(ctx.Rsp), len);
    }
    ResumeThread(thread);
    return got ? int(len) : -1;
}

namespace detail
{
inline DWORD64* Reg(CONTEXT& c, int r)
{
    switch (r)
    {
    case 0: return &c.Rax; case 1: return &c.Rcx; case 2: return &c.Rdx; case 3: return &c.Rbx;
    case 4: return &c.Rsp; case 5: return &c.Rbp; case 6: return &c.Rsi; case 7: return &c.Rdi;
    case 8: return &c.R8; case 9: return &c.R9; case 10: return &c.R10; case 11: return &c.R11;
    case 12: return &c.R12; case 13: return &c.R13; case 14: return &c.R14; default: return &c.R15;
    }
}
// Registers that may hold a stack address an unwind reads through: moved onto the copy.
inline void Rebase(CONTEXT& c, uint64_t lo, uint64_t hi, int64_t delta)
{
    DWORD64* regs[] = { &c.Rbx, &c.Rbp, &c.Rsi, &c.Rdi, &c.R12, &c.R13, &c.R14, &c.R15 };
    for (DWORD64* r : regs) if (*r >= lo && *r < hi) *r = DWORD64(int64_t(*r) + delta);
}
// Set on a thread while it reads memory that may fault on purpose (a guarded unwind or load), so a fault logger can pass over
// faults this code catches itself.
// (__try allows no object with a destructor in its function, so the flag is set and cleared by hand.)
inline thread_local bool t_guardedRead = false;
inline bool VirtualUnwindGuarded(DWORD64 imageBase, CONTEXT& ctx, PRUNTIME_FUNCTION fe)
{
    bool done = false;
    t_guardedRead = true;
    __try
    {
        void* handlerData = nullptr; DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fe, &ctx, &handlerData, &establisher, nullptr);
        done = true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { done = false; }
    t_guardedRead = false;
    return done;
}
inline bool LoadU64Guarded(const uint64_t* p, uint64_t& v)
{
    bool done = false;
    t_guardedRead = true;
    __try { v = *p; done = true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { done = false; }
    t_guardedRead = false;
    return done;
}
inline bool InImage(uint64_t pc)
{
    MEMORY_BASIC_INFORMATION mbi;
    return VirtualQuery(reinterpret_cast<void*>(pc), &mbi, sizeof mbi) && mbi.Type == MEM_IMAGE;
}
inline bool CopyGuarded(void* to, uint64_t from, size_t n)
{
    bool done = false;
    t_guardedRead = true;
    __try { memcpy(to, reinterpret_cast<const void*>(from), n); done = true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { done = false; }
    t_guardedRead = false;
    return done;
}
}  // namespace detail

// The unwind entry of the function pc is in, copied. RtlLookupFunctionEntry reads an image's
// table without a guard, and the thread is running again by now: it can unload the module
// meanwhile (the game unloads all of its modules when it closes). Here an image's table is read
// guarded, and no ntdll lock is held if a read faults. Generated code still goes through ntdll.
inline bool FindFunction(uint64_t pc, uint64_t& base, RUNTIME_FUNCTION& f)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(reinterpret_cast<void*>(pc), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return false;
    if (mbi.Type != MEM_IMAGE)
    {
        DWORD64 b = 0;
        PRUNTIME_FUNCTION e = RtlLookupFunctionEntry(pc, &b, nullptr);
        base = b;
        return e && detail::CopyGuarded(&f, reinterpret_cast<uint64_t>(e), sizeof f);
    }
    base = reinterpret_cast<uint64_t>(mbi.AllocationBase);
    IMAGE_DOS_HEADER dos; IMAGE_NT_HEADERS64 nt;
    if (!detail::CopyGuarded(&dos, base, sizeof dos) || dos.e_magic != IMAGE_DOS_SIGNATURE) return false;
    if (!detail::CopyGuarded(&nt, base + dos.e_lfanew, sizeof nt) || nt.Signature != IMAGE_NT_SIGNATURE
        || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    const IMAGE_DATA_DIRECTORY dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    const DWORD rva = DWORD(pc - base);
    DWORD lo = 0, hi = dir.VirtualAddress ? dir.Size / DWORD(sizeof f) : 0;
    while (lo < hi)
    {
        const DWORD mid = lo + (hi - lo) / 2;
        if (!detail::CopyGuarded(&f, base + dir.VirtualAddress + uint64_t(mid) * sizeof f, sizeof f)) return false;
        if (rva < f.BeginAddress) hi = mid;
        else if (rva >= f.EndAddress) lo = mid + 1;
        else return !(f.UnwindData & 1) || detail::CopyGuarded(&f, base + (f.UnwindData & ~DWORD(1)), sizeof f);
    }
    return false;
}

// Walks the copied stack (thread running again). ctx is the context CaptureSuspended returned,
// copyLen its result. Fills pcs leaf first; returns the depth. truncated: the walk stopped early.
inline int Unwind(CONTEXT ctx, uint8_t* copyEnd, size_t copyLen, uint64_t* pcs, int max, bool* truncated)
{
    *truncated = false;
    if (max <= 0) return 0;
    int n = 0;
    pcs[n++] = ctx.Rip;
    if (copyLen < 8) { *truncated = true; return n; }
    const uint64_t origLo = ctx.Rsp, origHi = ctx.Rsp + copyLen;
    const uint64_t copyLo = uint64_t(copyEnd - copyLen), copyHi = uint64_t(copyEnd);
    const int64_t delta = int64_t(copyLo - origLo);
    ctx.Rsp = copyLo;
    detail::Rebase(ctx, origLo, origHi, delta);
    while (n < max)
    {
        if (ctx.Rsp < copyLo || ctx.Rsp >= copyHi) { *truncated = ctx.Rsp != copyHi; break; }
        uint64_t imageBase = 0;
        RUNTIME_FUNCTION fe;
        const uint64_t prevRsp = ctx.Rsp;
        if (!FindFunction(ctx.Rip, imageBase, fe))
        {
            // only the leaf may lack unwind information, and only inside a loaded image
            if (n != 1 || !detail::InImage(ctx.Rip)) { *truncated = true; break; }
            uint64_t ret;
            if (ctx.Rsp + 8 > copyHi || !detail::LoadU64Guarded(reinterpret_cast<const uint64_t*>(ctx.Rsp), ret)) { *truncated = true; break; }
            ctx.Rip = ret; ctx.Rsp += 8;
        }
        else
        {
            // a frame register that points outside the copy would make the unwind read the live stack
            uint8_t info[4];
            if (!detail::CopyGuarded(info, imageBase + (fe.UnwindData & ~DWORD(1)), sizeof info)) { *truncated = true; break; }
            int frameReg = (fe.UnwindData & 1) ? 0 : info[3] & 0xF;
            if (frameReg)
            {
                uint64_t v = *detail::Reg(ctx, frameReg);
                if (v < copyLo || v >= copyHi) { *truncated = true; break; }
            }
            if (!detail::VirtualUnwindGuarded(imageBase, ctx, &fe)) { *truncated = true; break; }
            detail::Rebase(ctx, origLo, origHi, delta);
        }
        if (!ctx.Rip) break;                    // the thread's first frame
        if (ctx.Rsp <= prevRsp) { *truncated = true; break; }
        pcs[n++] = ctx.Rip;
    }
    return n;
}

// Cost of one sample in QPC ticks.
struct Cost { int64_t suspended = 0, total = 0; };

// One sample of a target: suspend/copy/resume, then unwind. Returns the depth, or -1.
inline int SampleOnce(const Target& t, CopyBuffer& buf, uint64_t* pcs, int max, bool* truncated, Cost* cost = nullptr)
{
    alignas(16) CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    LARGE_INTEGER t0, t1, t2;
    QueryPerformanceCounter(&t0);
    int len = CaptureSuspended(t.thread, t.stackLo, t.stackHi, ctx, buf.end());
    QueryPerformanceCounter(&t1);
    if (len < 0) return -1;
    int depth = Unwind(ctx, buf.end(), size_t(len), pcs, max, truncated);
    QueryPerformanceCounter(&t2);
    if (cost) { cost->suspended = t1.QuadPart - t0.QuadPart; cost->total = t2.QuadPart - t0.QuadPart; }
    return depth;
}

// ---- the module's sampler ------------------------------------------------------------------
inline Block* g_block;
inline HANDLE g_wake;
inline volatile DWORD g_gameTid;
inline DWORD (*g_renderTidFn)();       // the render thread when known (the D3D12 shader API's presenting thread)

// Game thread, once per frame: remembers which thread that is.
inline void SetGameThread() { DWORD id = GetCurrentThreadId(); if (g_gameTid != id) g_gameTid = id; }
inline void SetRenderThreadSource(DWORD (*fn)()) { g_renderTidFn = fn; }

inline void Publish(Block* b, uint32_t role, DWORD tid, int64_t qpc, const uint64_t* pcs, int depth, bool truncated)
{
    Header& h = b->header;
    int64_t i = h.sampleCount;
    Sample& s = b->samples[size_t(i % SampleCapacity)];
    s.seq = -1;
    MemoryBarrier();
    s.qpc = qpc; s.role = role; s.tid = tid; s.depth = uint32_t(depth); s.flags = truncated ? FlagTruncated : 0;
    for (int k = 0; k < depth; k++) s.pc[k] = pcs[k];
    MemoryBarrier();
    s.seq = i;
    h.sampleCount = i + 1;
}

inline DWORD WINAPI SamplerThread(LPVOID)
{
    Block* b = g_block;
    Header& h = b->header;
    CopyBuffer buf;
    if (!buf.Init()) return 0;
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    Target targets[2];
    uint64_t pcs[MaxFrames];
    for (;;)
    {
        WaitForSingleObject(g_wake, INFINITE);
        h.active = 1;
        while (h.request == 1 && int64_t(GetTickCount64()) - h.keepAliveMs < KeepAliveMs)
        {
            DWORD want[2] = { g_gameTid, g_renderTidFn ? g_renderTidFn() : 0 };
            if (want[1] == want[0]) want[1] = 0;   // not queued: the game thread presents
            h.gameTid = want[0]; h.renderTid = want[1];
            for (int r = 0; r < 2; r++)
            {
                if (targets[r].tid != want[r]) { if (want[r]) targets[r].Open(want[r]); else targets[r].Close(); }
                if (!targets[r].thread) continue;
                LARGE_INTEGER q; QueryPerformanceCounter(&q);
                bool truncated = false;
                Cost cost;
                int depth = SampleOnce(targets[r], buf, pcs, MaxFrames, &truncated, &cost);
                if (depth < 0) { h.samplesFailed = h.samplesFailed + 1; continue; }
                Publish(b, uint32_t(r), targets[r].tid, q.QuadPart, pcs, depth, truncated);
                LARGE_INTEGER e; QueryPerformanceCounter(&e);
                h.suspendedTicks = h.suspendedTicks + cost.suspended;
                h.workTicks = h.workTicks + (e.QuadPart - q.QuadPart);
                h.samplesTaken = h.samplesTaken + 1;
            }
            uint32_t us = h.intervalUs ? h.intervalUs : DefaultIntervalUs;
            if (us < 250) us = 250;
            if (timer)
            {
                LARGE_INTEGER due; due.QuadPart = -int64_t(us) * 10;
                if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE);
                else Sleep(1);
            }
            else Sleep(1);
        }
        h.active = 0;
        targets[0].Close(); targets[1].Close();
    }
}

// Creates the block, the wake event and the (waiting) sampler thread. Any thread; once.
inline bool Open()
{
    if (g_block) return true;
    wchar_t name[64];
    BlockName(name, 64, GetCurrentProcessId());
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(sizeof(Block)), name);
    if (!map) return false;
    auto* b = static_cast<Block*>(MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, sizeof(Block)));
    if (!b) { CloseHandle(map); return false; }
    WakeName(name, 64, GetCurrentProcessId());
    g_wake = CreateEventW(nullptr, FALSE, FALSE, name);
    if (!g_wake) { UnmapViewOfFile(b); CloseHandle(map); return false; }
    Header& h = b->header;
    h.version = Version;
    h.sampleCapacity = SampleCapacity; h.maxFrames = MaxFrames;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); h.qpcFrequency = f.QuadPart;
    h.processId = GetCurrentProcessId();
    MemoryBarrier();
    h.magic = Magic;
    g_block = b;
    HANDLE t = CreateThread(nullptr, 0, SamplerThread, nullptr, 0, nullptr);
    if (!t) return false;
    SetThreadPriority(t, THREAD_PRIORITY_HIGHEST);   // samples on time; it sleeps between them
    CloseHandle(t);
    return true;
}
}  // namespace profiler
