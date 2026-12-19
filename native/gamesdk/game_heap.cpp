// The allocation functions of a DLL built on these sources (filesystem_stdio, materialsystem), routed to the game's allocator.
//
// Memory crosses the module boundary in both directions: the KeyValues objects built here are freed by the
// game's own copy of the class, and the stock DLL allocates everything through tier0's g_pMemAlloc. Every
// block therefore has to come from, and go back to, that allocator. The C allocation functions are renamed to
// the g64sdk_ ones inside the SDK sources (build-gamesdk.cmd); the C++ forms are replaced here for the whole DLL.
#include "game_memory.h"

#include <cstddef>
#include <new>

extern "C" {

void* g64sdk_malloc(size_t bytes) { return g64sdk::allocateGameMemory(bytes ? bytes : 1); }
void g64sdk_free(void* block) { g64sdk::freeGameMemory(block); }
void* g64sdk_realloc(void* block, size_t bytes) { return g64sdk::reallocateGameMemory(block, bytes ? bytes : 1); }

}   // extern "C"

namespace {

void* allocateOrThrow(size_t bytes) {
    if (void* const block = g64sdk::allocateGameMemory(bytes ? bytes : 1)) return block;
    throw std::bad_alloc();
}

}   // namespace

void* operator new(size_t bytes) { return allocateOrThrow(bytes); }
void* operator new[](size_t bytes) { return allocateOrThrow(bytes); }
void* operator new(size_t bytes, const std::nothrow_t&) noexcept { return g64sdk::allocateGameMemory(bytes ? bytes : 1); }
void* operator new[](size_t bytes, const std::nothrow_t&) noexcept { return g64sdk::allocateGameMemory(bytes ? bytes : 1); }

void operator delete(void* block) noexcept { g64sdk::freeGameMemory(block); }
void operator delete[](void* block) noexcept { g64sdk::freeGameMemory(block); }
void operator delete(void* block, size_t) noexcept { g64sdk::freeGameMemory(block); }
void operator delete[](void* block, size_t) noexcept { g64sdk::freeGameMemory(block); }
void operator delete(void* block, const std::nothrow_t&) noexcept { g64sdk::freeGameMemory(block); }
void operator delete[](void* block, const std::nothrow_t&) noexcept { g64sdk::freeGameMemory(block); }
