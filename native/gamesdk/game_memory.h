// The game's allocator, for memory that crosses the interface and that the caller frees (or that we free for it):
// the stock DLL allocates and frees these through tier0's g_pMemAlloc, so the engine's own allocator is the owner.
#pragma once
#include <cstddef>

namespace g64sdk {

// Without tier0 loaded (an offline test process) both fall back to the C runtime, which is consistent as long as
// tier0 is loaded or absent for the whole life of the block.
void* allocateGameMemory(size_t bytes);
void freeGameMemory(void* block);
// Resizes a block of game memory (null `block` allocates); null with the old block kept when the allocation fails.
void* reallocateGameMemory(void* block, size_t bytes);

// A copy of `text` in game memory, or null when the allocation fails.
char* duplicateToGameMemory(const char* text, size_t length);

}   // namespace g64sdk
