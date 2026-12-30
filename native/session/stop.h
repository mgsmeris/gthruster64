// One stop of another thread of this process for a stack (session/sampler.h). The thread stands still from SuspendThread to
// ResumeThread, and that span is measured. It is kept short whatever else the computer does meanwhile, because a thread that takes
// stacks and is itself kept waiting inside the span keeps the game waiting with it:
//  - other threads: the span runs at the highest priority of the process's class, so none of the game's threads takes the processor
//    away. Outside the span the taking thread has the priority it came with
//  - locks: none is taken. The stack's ends are read from the thread's own block (NT_TIB), not asked of the address space, whose
//    lock a thread that maps a file or grows a heap may hold; where Windows does not give the block they are asked of it before the
//    stop. The unwinding, with the loader's locks, comes after the resume
//  - memory that has to be fetched first: the pages the copy goes to are written by every stop, which keeps them in memory, and are
//    locked into it as far as the process may lock pages
//  - a long copy: at most MaxStoppedWords from the stack pointer up
// What is left are interrupts and threads of real-time priority, of which the game has none.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include "../stackcopy.h"

namespace session
{
class StoppedStack
{
public:
    // The innermost frames a sample keeps (longframe::MaxDepth) lie within so much of the stack unless their locals together are
    // larger; the stack is cut off there then, and the sample has the frames up to the cut.
    static constexpr size_t MaxStoppedWords = 4096;

    // By the thread that takes the stacks.
    StoppedStack() : usualPriority_(GetThreadPriority(GetCurrentThread()))
    {
        VirtualLock(copy_.get(), LockedBytes);
    }
    ~StoppedStack()
    {
        VirtualUnlock(copy_.get(), LockedBytes);
    }

    // The return addresses of `thread`, innermost first; 0 when it could not be stopped or read. `stoppedTicks` is the time it
    // stood still for them.
    int Take(HANDLE thread, DWORD64* out, int capacity, uint64_t& stoppedTicks)
    {
        stoppedTicks = 0;
        DWORD64 low = 0, high = 0;
        const NT_TIB* const block = BlockOf(thread);
        if (!block && !CommittedStack(thread, low, high)) return 0;
        StackCopy& copy = *copy_;
        copy.count = 0;
        copy.context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;      // all an unwind reads
        const HANDLE self = GetCurrentThread();
        SetThreadPriority(self, THREAD_PRIORITY_TIME_CRITICAL);
        const uint64_t before = __rdtsc();
        const bool stopped = SuspendThread(thread) != DWORD(-1);
        if (stopped)
        {
            // GetThreadContext returns once the thread stands still. Its block is only read then: a thread that has ended has none.
            if (GetThreadContext(thread, &copy.context))
            {
                if (block)
                {
                    low = reinterpret_cast<DWORD64>(block->StackLimit);
                    high = reinterpret_cast<DWORD64>(block->StackBase);
                }
                // Below `low` lies the guard page, which must not be read: the thread's stack could not grow any more after that.
                const DWORD64 top = copy.context.Rsp & ~DWORD64(7);
                if (top >= low && top < high)
                {
                    copy.base = top;
                    copy.count = (std::min)(size_t((high - top) / 8), MaxStoppedWords);
                    memcpy(copy.words, reinterpret_cast<const void*>(top), copy.count * 8);
                }
            }
            ResumeThread(thread);
            stoppedTicks = __rdtsc() - before;
        }
        SetThreadPriority(self, usualPriority_);
        return copy.count ? UnwindStackCopy(copy, out, capacity) : 0;
    }

private:
    // The thread's own block, which begins with its stack's ends. It is asked for before every stop: a handle may be another
    // thread's from one stop to the next.
    static const NT_TIB* BlockOf(HANDLE thread)
    {
        using QueryFn = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
        static const auto query = reinterpret_cast<QueryFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
        struct { LONG exitStatus; void* block; void* process; void* id; ULONG_PTR affinity; LONG priority, basePriority; } basic{};
        constexpr int ThreadBasicInformation = 0;
        return query && query(thread, ThreadBasicInformation, &basic, sizeof basic, nullptr) >= 0 ? static_cast<const NT_TIB*>(basic.block) : nullptr;
    }

    // The committed part of the stack `thread` is on, asked of the address space while the thread runs. A stack is one allocation:
    // reserved from its lower end, then its guard page, then what is committed, up to its base. When the stack has grown by the time
    // the thread stands still, a stack pointer below `low` is turned down like any other that is not on the stack.
    static bool CommittedStack(HANDLE thread, DWORD64& low, DWORD64& high)
    {
        CONTEXT running;
        running.ContextFlags = CONTEXT_CONTROL;
        MEMORY_BASIC_INFORMATION region{};
        if (!GetThreadContext(thread, &running) || !VirtualQuery(reinterpret_cast<const void*>(running.Rsp), &region, sizeof region)) return false;
        const void* const stack = region.AllocationBase;
        for (const void* at = stack; VirtualQuery(at, &region, sizeof region) && region.AllocationBase == stack; at = static_cast<const char*>(region.BaseAddress) + region.RegionSize)
            if (region.State == MEM_COMMIT && !(region.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
            {
                low = reinterpret_cast<DWORD64>(region.BaseAddress);
                high = low + region.RegionSize;
                return true;
            }
        return false;
    }

    static constexpr size_t LockedBytes = offsetof(StackCopy, words) + MaxStoppedWords * sizeof(DWORD64);
    const std::unique_ptr<StackCopy> copy_ = std::make_unique<StackCopy>();
    const int usualPriority_;
};
}
