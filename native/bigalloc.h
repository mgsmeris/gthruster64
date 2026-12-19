// Large-block allocator for the engine's IMemAlloc (tier0.dll g_pMemAlloc).
//
// The engine sends every block over 2048 bytes to the Windows heap, which is slow for
// these sizes and much slower when several threads allocate (docs/allocator.md). This
// takes over blocks of 2049 bytes to 4 MiB; smaller and larger ones stay with the engine.
//
// Layout: one reserved address range, split into one 4 GiB span per size class (44
// classes, 4 per doubling). A block is a fixed slot in its class span, so the class and
// the block size follow from the address alone: no headers, and "is this block ours" is
// one range check. Freed slots are reused first-in-last-out. Slots of 64 KiB and more
// are handed back to the system when more than WarmBudget bytes of them sit unused.
//
// Every block keeps TailPad readable bytes after its end. Source reads whole words past
// the end of buffers (bf_read fetches 32 bits at a time); on the Windows heap that lands in
// the next heap block, but a block of ours that ended at its slot's end could be followed
// by an uncommitted slot and the read would fault (net.ReadFloat on a large net message).
//
// Install swaps the Alloc/Realloc/Free/GetSize entries of the allocator's vtable in
// memory. Once installed it cannot be removed: blocks of ours stay alive in the game.
#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace bigalloc
{
constexpr size_t MinSize = 2049;
constexpr size_t MaxSize = 4u << 20;              // slot size, TailPad included
constexpr size_t TailPad = 16;                     // readable bytes kept after every block
constexpr int NumClasses = 44;                 // 2560 bytes ... 4 MiB
constexpr uint64_t ClassSpan = 4ull << 30;
constexpr uint32_t BigSlot = 64u << 10;        // from this slot size: given back when over budget
constexpr int64_t WarmBudget = 64ll << 20;     // unused-but-kept bytes in big slots
constexpr uint32_t SmallCommitChunk = 1u << 20;

struct Class
{
    SRWLOCK lock;
    char* base;
    uint32_t slotSize, maxSlots;
    uint32_t bump;             // slots [0, bump) have been handed out at least once
    uint64_t committedEnd;     // small classes: bytes committed from base
    uint32_t* warm;            // free slots, memory still committed
    uint32_t warmCount, warmCap;
    uint32_t* cold;            // free slots, memory given back (big classes only)
    uint32_t coldCount, coldCap;
    uint64_t allocs, recommits, decommits;
};

inline Class g_classes[NumClasses];
inline char* g_arena;
inline std::atomic<int64_t> g_warmBytes;
inline std::atomic<uint64_t> g_fallbacks;

inline int ClassOf(size_t n)   // n in [MinSize, MaxSize]
{
    unsigned long bit;
    size_t m = n - 1;
    _BitScanReverse64(&bit, m);
    int d = static_cast<int>(bit) - 11;
    return d * 4 + static_cast<int>((m - (size_t(2048) << d)) >> (d + 9));
}

inline uint32_t ClassSize(int c)
{
    int d = c / 4, s = c % 4;
    return (2048u << d) + (s + 1) * (512u << d);
}

inline bool Owns(const void* p)
{
    return static_cast<uint64_t>(static_cast<const char*>(p) - g_arena) < NumClasses * ClassSpan;
}

inline size_t SizeOf(const void* p)   // usable bytes: the slot without its tail pad
{
    return g_classes[static_cast<uint64_t>(static_cast<const char*>(p) - g_arena) / ClassSpan].slotSize - TailPad;
}

// The index stacks are reserved in full. Room for a slot's index is committed when the
// slot is first handed out (Reserve), so freeing a block can never fail:
// warmCount + coldCount <= bump <= warmCap (and <= coldCap in the big classes).
inline bool Reserve(uint32_t* stack, uint32_t& cap, uint32_t idx)
{
    if (idx < cap) return true;
    if (!VirtualAlloc(stack + cap, 65536, MEM_COMMIT, PAGE_READWRITE)) return false;
    cap += 65536 / sizeof(uint32_t);
    return true;
}

inline void Push(uint32_t* stack, uint32_t& count, uint32_t idx) { stack[count++] = idx; }

inline bool Init()
{
    if (g_arena) return true;
    auto arena = static_cast<char*>(VirtualAlloc(nullptr, NumClasses * ClassSpan, MEM_RESERVE, PAGE_NOACCESS));
    if (!arena) return false;
    for (int c = 0; c < NumClasses; c++)
    {
        Class& k = g_classes[c];
        InitializeSRWLock(&k.lock);
        k.base = arena + c * ClassSpan;
        k.slotSize = ClassSize(c);
        k.maxSlots = static_cast<uint32_t>(ClassSpan / k.slotSize);
        size_t stackBytes = (size_t(k.maxSlots) * sizeof(uint32_t) + 65535) & ~size_t(65535);
        k.warm = static_cast<uint32_t*>(VirtualAlloc(nullptr, stackBytes, MEM_RESERVE, PAGE_NOACCESS));
        k.cold = static_cast<uint32_t*>(VirtualAlloc(nullptr, stackBytes, MEM_RESERVE, PAGE_NOACCESS));
        if (!k.warm || !k.cold) return false;
    }
    g_arena = arena;
    return true;
}

inline void* Alloc(size_t n)
{
    Class& k = g_classes[ClassOf(n)];
    const bool big = k.slotSize >= BigSlot;
    uint32_t idx;
    bool commit = false;
    AcquireSRWLockExclusive(&k.lock);
    if (k.warmCount)
    {
        idx = k.warm[--k.warmCount];
        if (big) g_warmBytes.fetch_sub(k.slotSize, std::memory_order_relaxed);
    }
    else if (k.coldCount) { idx = k.cold[--k.coldCount]; commit = true; k.recommits++; }
    else if (k.bump < k.maxSlots)
    {
        idx = k.bump;
        if (!Reserve(k.warm, k.warmCap, idx) || (big && !Reserve(k.cold, k.coldCap, idx)))
        {
            ReleaseSRWLockExclusive(&k.lock);
            return nullptr;   // the caller falls back to the engine
        }
        if (big) commit = true;
        else
        {
            uint64_t end = uint64_t(idx + 1) * k.slotSize;
            if (end > k.committedEnd)
            {
                uint64_t to = (end + SmallCommitChunk - 1) & ~uint64_t(SmallCommitChunk - 1);
                if (!VirtualAlloc(k.base + k.committedEnd, to - k.committedEnd, MEM_COMMIT, PAGE_READWRITE))
                {
                    ReleaseSRWLockExclusive(&k.lock);
                    return nullptr;
                }
                k.committedEnd = to;
            }
        }
        k.bump++;
    }
    else { ReleaseSRWLockExclusive(&k.lock); return nullptr; }
    k.allocs++;
    ReleaseSRWLockExclusive(&k.lock);

    char* p = k.base + uint64_t(idx) * k.slotSize;
    if (commit && !VirtualAlloc(p, k.slotSize, MEM_COMMIT, PAGE_READWRITE))
    {
        AcquireSRWLockExclusive(&k.lock);   // out of memory: the slot stays ours, uncommitted
        Push(k.cold, k.coldCount, idx);
        ReleaseSRWLockExclusive(&k.lock);
        return nullptr;
    }
    return p;
}

inline void Free(void* p)
{
    uint64_t off = static_cast<uint64_t>(static_cast<char*>(p) - g_arena);
    Class& k = g_classes[off / ClassSpan];
    uint32_t idx = static_cast<uint32_t>((off % ClassSpan) / k.slotSize);
    if (k.slotSize >= BigSlot)
    {
        if (g_warmBytes.fetch_add(k.slotSize, std::memory_order_relaxed) + k.slotSize > WarmBudget)
        {
            g_warmBytes.fetch_sub(k.slotSize, std::memory_order_relaxed);
            VirtualFree(k.base + uint64_t(idx) * k.slotSize, k.slotSize, MEM_DECOMMIT);
            AcquireSRWLockExclusive(&k.lock);
            k.decommits++;
            Push(k.cold, k.coldCount, idx);
            ReleaseSRWLockExclusive(&k.lock);
            return;
        }
    }
    AcquireSRWLockExclusive(&k.lock);
    Push(k.warm, k.warmCount, idx);
    ReleaseSRWLockExclusive(&k.lock);
}

// ---- IMemAlloc vtable hooks ---------------------------------------------------------------
// Slots in the shipped tier0 (checked by Install): 0/1 Alloc, 2/3 Realloc, 4/5 Free,
// 8 GetSize. tier0 itself only reaches these through the vtable.
using AllocFn = void* (*)(void*, size_t);
using ReallocFn = void* (*)(void*, void*, size_t);
using FreeFn = void (*)(void*, void*);
using SizeFn = size_t (*)(void*, void*);
inline AllocFn g_origAlloc;
inline ReallocFn g_origRealloc;
inline FreeFn g_origFree;
inline SizeFn g_origSize;

inline void* HookAlloc(void* self, size_t n)
{
    if (n >= MinSize && n + TailPad <= MaxSize)
    {
        if (void* p = Alloc(n + TailPad)) return p;
        g_fallbacks.fetch_add(1, std::memory_order_relaxed);
    }
    return g_origAlloc(self, n);
}

inline void HookFree(void* self, void* p)
{
    if (Owns(p)) Free(p);
    else g_origFree(self, p);
}

inline void* HookRealloc(void* self, void* p, size_t n)
{
    if (!p) return HookAlloc(self, n);
    if (!Owns(p)) return g_origRealloc(self, p, n);   // an engine block stays an engine block
    if (!n) { Free(p); return nullptr; }
    size_t old = SizeOf(p);
    if (n <= old && n * 2 > old) return p;
    void* q = HookAlloc(self, n);
    if (!q) return nullptr;
    memcpy(q, p, n < old ? n : old);
    Free(p);
    return q;
}

inline size_t HookSize(void* self, void* p)
{
    return Owns(p) ? SizeOf(p) : g_origSize(self, p);
}

// memAlloc: the IMemAlloc object (*g_pMemAlloc). Returns false and changes nothing if the
// vtable does not look like the one this was written for.
inline bool Install(void* memAlloc)
{
    if (g_origAlloc) return true;
    auto vt = *static_cast<void***>(memAlloc);
    if (vt[0] != vt[1] || vt[2] != vt[3] || vt[4] != vt[5] || vt[0] == vt[2] || vt[4] == vt[8]) return false;
    if (!Init()) return false;
    DWORD old;
    if (!VirtualProtect(vt, 9 * sizeof(void*), PAGE_READWRITE, &old)) return false;
    g_origAlloc = reinterpret_cast<AllocFn>(vt[0]);
    g_origRealloc = reinterpret_cast<ReallocFn>(vt[2]);
    g_origFree = reinterpret_cast<FreeFn>(vt[4]);
    g_origSize = reinterpret_cast<SizeFn>(vt[8]);
    // Free, GetSize and Realloc first: they must know our blocks before Alloc makes any.
    InterlockedExchangePointer(&vt[8], reinterpret_cast<void*>(&HookSize));
    InterlockedExchangePointer(&vt[4], reinterpret_cast<void*>(&HookFree));
    InterlockedExchangePointer(&vt[5], reinterpret_cast<void*>(&HookFree));
    InterlockedExchangePointer(&vt[2], reinterpret_cast<void*>(&HookRealloc));
    InterlockedExchangePointer(&vt[3], reinterpret_cast<void*>(&HookRealloc));
    InterlockedExchangePointer(&vt[0], reinterpret_cast<void*>(&HookAlloc));
    InterlockedExchangePointer(&vt[1], reinterpret_cast<void*>(&HookAlloc));
    VirtualProtect(vt, 9 * sizeof(void*), old, &old);
    return true;
}

struct Totals { uint64_t allocs, recommits, decommits, fallbacks, liveBytes, warmBytes, coldBytes; };

inline Totals Stats()
{
    Totals t = {};
    for (Class& k : g_classes)
    {
        AcquireSRWLockShared(&k.lock);
        t.allocs += k.allocs; t.recommits += k.recommits; t.decommits += k.decommits;
        t.liveBytes += uint64_t(k.bump - k.warmCount - k.coldCount) * k.slotSize;
        t.warmBytes += uint64_t(k.warmCount) * k.slotSize;
        t.coldBytes += uint64_t(k.coldCount) * k.slotSize;
        ReleaseSRWLockShared(&k.lock);
    }
    t.fallbacks = g_fallbacks.load();
    return t;
}
}
