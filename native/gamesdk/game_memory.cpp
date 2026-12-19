#include "game_memory.h"

#include <atomic>
#include <cstdlib>
#include <cstring>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace g64sdk {
namespace {

// Slots of tier0's IMemAlloc in the x64 build, read from the stock DLL's wrappers (36 3B0 alloc: vtable + 8, 363D0 free: vtable + 0x28).
constexpr size_t kAllocSlot = 1;
constexpr size_t kFreeSlot = 5;
// Realloc(void*, size_t): CStdMemAlloc's vtable (tier0 3CD70) has the same function at slots 2 and 3, block in rdx and size in r8
// (the pairs at 0/1 and 4/5 are Alloc and Free, each folded to one body).
constexpr size_t kReallocSlot = 3;

using AllocFn = void* (*)(void* self, size_t bytes);
using FreeFn = void (*)(void* self, void* block);
using ReallocFn = void* (*)(void* self, void* block, size_t bytes);

void** findMemAlloc() {
    static std::atomic<void**> cached{nullptr};
    void** found = cached.load(std::memory_order_acquire);
    if (found) return found;
    const HMODULE tier0 = GetModuleHandleA("tier0.dll");
    if (!tier0) return nullptr;
    // g_pMemAlloc is a data export: the address of the interface pointer.
    void*** exported = reinterpret_cast<void***>(GetProcAddress(tier0, "g_pMemAlloc"));
    if (!exported || !*exported) return nullptr;
    cached.store(*exported, std::memory_order_release);
    return *exported;
}

}   // namespace

void* allocateGameMemory(size_t bytes) {
    if (void** const allocator = findMemAlloc())
        return reinterpret_cast<AllocFn>((*reinterpret_cast<void***>(allocator))[kAllocSlot])(allocator, bytes);
    return std::malloc(bytes);
}

void freeGameMemory(void* block) {
    if (!block) return;
    if (void** const allocator = findMemAlloc())
        reinterpret_cast<FreeFn>((*reinterpret_cast<void***>(allocator))[kFreeSlot])(allocator, block);
    else
        std::free(block);
}

void* reallocateGameMemory(void* block, size_t bytes) {
    if (void** const allocator = findMemAlloc())
        return reinterpret_cast<ReallocFn>((*reinterpret_cast<void***>(allocator))[kReallocSlot])(allocator, block, bytes);
    return std::realloc(block, bytes);
}

char* duplicateToGameMemory(const char* text, size_t length) {
    char* const copy = static_cast<char*>(allocateGameMemory(length + 1));
    if (!copy) return nullptr;
    std::memcpy(copy, text, length);
    copy[length] = '\0';
    return copy;
}

}   // namespace g64sdk
