#include "game_memory.h"

#include <atomic>
#include <cstdlib>
#include <cstring>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace g64fs {
namespace {

// Slots of tier0's IMemAlloc in the x64 build, read from the stock DLL's wrappers (36 3B0 alloc: vtable + 8, 363D0 free: vtable + 0x28).
constexpr size_t kAllocSlot = 1;
constexpr size_t kFreeSlot = 5;

using AllocFn = void* (*)(void* self, size_t bytes);
using FreeFn = void (*)(void* self, void* block);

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

char* duplicateToGameMemory(const char* text, size_t length) {
    char* const copy = static_cast<char*>(allocateGameMemory(length + 1));
    if (!copy) return nullptr;
    std::memcpy(copy, text, length);
    copy[length] = '\0';
    return copy;
}

}   // namespace g64fs
