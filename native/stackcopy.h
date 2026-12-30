// The stack of another thread of this process, read while the thread is suspended for as short a time as a copy takes. Used where a
// hang, a long frame or a sample is reported (gthruster64_dll.cpp), and by the tests that measure what a sample costs.
#pragma once
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>

struct StackCopy
{
    static constexpr size_t MaxWords = 32 * 1024;   // 256 KB from the stack pointer up: far more than the frames a report keeps
    CONTEXT context;
    DWORD64 base;     // the address words[0] was read from
    size_t count;     // words copied
    DWORD64 words[MaxWords];
};

// Threads inside a guarded unwind: a fault there is expected and caught, so the fault logger leaves it alone.
inline std::atomic<DWORD> g_unwinders[4];

inline int EnterUnwind()
{
    const DWORD id = GetCurrentThreadId();
    for (int i = 0; i < int(std::size(g_unwinders)); i++)
    {
        DWORD none = 0;
        if (g_unwinders[i].compare_exchange_strong(none, id)) return i;
    }
    return -1;
}

inline void LeaveUnwind(int slot)
{
    if (slot >= 0) g_unwinders[slot].store(0);
}

inline bool InUnwind()
{
    const DWORD id = GetCurrentThreadId();
    for (const std::atomic<DWORD>& unwinder : g_unwinders)
        if (unwinder.load() == id) return true;
    return false;
}

// The return addresses from `ctx` outwards, innermost first, reading stack memory only from `low` up to `high`. A frame that
// lies outside them ends the walk; so does a fault while a frame is read (one that reaches past `high`), which is caught here.
inline int UnwindWithin(CONTEXT& ctx, DWORD64 low, DWORD64 high, DWORD64* out, int capacity)
{
    int count = 0;
    const int slot = EnterUnwind();
    __try
    {
        while (count < capacity && ctx.Rip)
        {
            out[count++] = ctx.Rip;
            if (ctx.Rsp < low || ctx.Rsp + 8 > high) break;
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
            if (!fn)
            {
                ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);   // a leaf: the return address is on top of the stack
                ctx.Rsp += 8;
            }
            else
            {
                void* handlerData = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx, &handlerData, &establisher, nullptr);
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    LeaveUnwind(slot);
    return count;
}

// The committed, readable memory around `address`, as the range a stack walk may read. False when there is none.
inline bool ReadableRange(DWORD64 address, DWORD64& low, DWORD64& high)
{
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        return false;
    low = reinterpret_cast<DWORD64>(mbi.BaseAddress);
    high = low + mbi.RegionSize;
    return true;
}

// For a thread that is suspended: its registers and its stack from the stack pointer up. The committed part of a stack ends
// at the stack's base, so the region the stack pointer is in is what there is to copy.
inline bool CopySuspendedStack(HANDLE thread, StackCopy& copy)
{
    copy.count = 0;
    copy.context.ContextFlags = CONTEXT_FULL;
    if (!GetThreadContext(thread, &copy.context)) return false;
    const DWORD64 top = copy.context.Rsp & ~DWORD64(7);
    DWORD64 low = 0, high = 0;
    if (!ReadableRange(top, low, high)) return false;
    copy.base = top;
    copy.count = (std::min)(size_t((high - top) / 8), StackCopy::MaxWords);
    memcpy(copy.words, reinterpret_cast<const void*>(top), copy.count * 8);
    return true;
}

// Unwinds a copy made by CopySuspendedStack. Every value in the copy that points into the copied part of the stack is moved
// to point into the copy (saved stack and frame pointers), and so are the registers, so the walk reads the copy and never the
// thread's stack, which is in use again.
inline int UnwindStackCopy(StackCopy& copy, DWORD64* out, int capacity)
{
    const DWORD64 first = copy.base, last = copy.base + copy.count * 8;
    const DWORD64 mine = reinterpret_cast<DWORD64>(copy.words);
    auto moved = [&](DWORD64 value) { return value >= first && value < last ? value - first + mine : value; };
    for (size_t i = 0; i < copy.count; i++) copy.words[i] = moved(copy.words[i]);
    CONTEXT& ctx = copy.context;
    for (DWORD64* reg : { &ctx.Rsp, &ctx.Rbp, &ctx.Rbx, &ctx.Rsi, &ctx.Rdi, &ctx.R12, &ctx.R13, &ctx.R14, &ctx.R15 }) *reg = moved(*reg);
    return UnwindWithin(ctx, mine, mine + copy.count * 8, out, capacity);
}

// Suspends `thread` for the copy only, then unwinds the copy. The calling thread has the highest priority of its class from
// before the suspension until after the resumption, so no other thread of the game takes its core while that thread stands still.
inline int SampleThreadStack(HANDLE thread, StackCopy& copy, DWORD64* out, int capacity)
{
    const HANDLE self = GetCurrentThread();
    const int priority = GetThreadPriority(self);
    SetThreadPriority(self, THREAD_PRIORITY_TIME_CRITICAL);
    const bool suspended = SuspendThread(thread) != DWORD(-1);
    const bool copied = suspended && CopySuspendedStack(thread, copy);
    if (suspended) ResumeThread(thread);
    SetThreadPriority(self, priority);
    return copied ? UnwindStackCopy(copy, out, capacity) : 0;
}
