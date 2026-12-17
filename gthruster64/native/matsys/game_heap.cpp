// The allocation functions of this DLL, routed to the game's allocator.
//
// Memory crosses the module boundary in both directions: the KeyValues objects built here are freed by the
// game's own copy of the class, and the stock DLL allocates everything through tier0's g_pMemAlloc. Every
// block therefore has to come from, and go back to, that allocator. The C allocation functions are renamed to
// the g64ms_ ones inside the SDK sources (build-matsystem.cmd); the C++ forms are replaced here for the whole DLL.
#include "game_memory.h"

#include <cstddef>
#include <new>

extern "C" {

void* g64ms_malloc(size_t bytes) { return g64ms::allocateGameMemory(bytes ? bytes : 1); }
void g64ms_free(void* block) { g64ms::freeGameMemory(block); }
void* g64ms_realloc(void* block, size_t bytes) { return g64ms::reallocateGameMemory(block, bytes ? bytes : 1); }

}   // extern "C"

namespace {

void* allocateOrThrow(size_t bytes) {
    if (void* const block = g64ms::allocateGameMemory(bytes ? bytes : 1)) return block;
    throw std::bad_alloc();
}

}   // namespace

void* operator new(size_t bytes) { return allocateOrThrow(bytes); }
void* operator new[](size_t bytes) { return allocateOrThrow(bytes); }
void* operator new(size_t bytes, const std::nothrow_t&) noexcept { return g64ms::allocateGameMemory(bytes ? bytes : 1); }
void* operator new[](size_t bytes, const std::nothrow_t&) noexcept { return g64ms::allocateGameMemory(bytes ? bytes : 1); }

void operator delete(void* block) noexcept { g64ms::freeGameMemory(block); }
void operator delete[](void* block) noexcept { g64ms::freeGameMemory(block); }
void operator delete(void* block, size_t) noexcept { g64ms::freeGameMemory(block); }
void operator delete[](void* block, size_t) noexcept { g64ms::freeGameMemory(block); }
void operator delete(void* block, const std::nothrow_t&) noexcept { g64ms::freeGameMemory(block); }
void operator delete[](void* block, const std::nothrow_t&) noexcept { g64ms::freeGameMemory(block); }
