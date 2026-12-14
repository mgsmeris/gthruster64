# The engine's memory allocator (tier0.dll)

Findings from the shipped tier0.dll (December 2026 build) and an offline benchmark
(`gthruster64/native/allocbench.cpp`, loads tier0.dll outside the game, patches nothing).

## How it works

`g_pMemAlloc` (export) points to a `CStdMemAlloc`. Vtable: slot 0 `Alloc(size)` (6BE0),
slot 2 `Realloc` (6CE0), slot 4 `Free` (6E50).

- Blocks up to 2048 bytes: a small-block heap. One pool per size class, 4 MB regions
  from `VirtualAlloc`, free lists that all threads share (lock-free, 128-bit
  compare-and-swap). No per-thread caches.
- Larger blocks: the C runtime, which is the Windows heap (`HeapAlloc`).

## Benchmark (ns per alloc+free, random sizes, random replacement)

| Test | Allocator | 1 thread | 4 threads | 8 threads |
|---|---|---|---|---|
| 16-64 B | engine | 20 | 236 | 541 |
| 16-64 B | Windows heap | 33 | 40 | 55 |
| 16-512 B | engine | 64 | 148 | 257 |
| 16-512 B | Windows heap | 129 | 242 | 354 |
| 512-2048 B | engine | 87 | 234 | 384 |
| 512-2048 B | Windows heap | 107 | 262 | 380 |
| 4-256 KB | engine | 1664 | 18976 | 41795 |
| 4-256 KB | Windows heap | 1411 | 17462 | 43302 |
| 1-8 MB | engine | 12071 | 54347 | 100389 |
| 1-8 MB | Windows heap | 14932 | 50700 | 100310 |

## What it means

- Small blocks on one thread are fast (20-90 ns). Replacing that path gains little for
  game-thread-only code.
- Tiny blocks slow down 10-25x when several threads allocate at once, because all
  threads fight over the same free lists.
- Large blocks are slow everywhere: 1.4-1.7 microseconds alone and 17-42 microseconds
  with other threads allocating. These are the sizes of model and texture data, and
  loading is exactly when several threads allocate at once.

## Not known yet

How many allocations of each size the game makes per frame and during a load, and from
which threads. The benchmark is synthetic. The module can count this in a run (hook
slots 0/2/4 of the vtable with the existing timers) before any replacement is written.

## The large-block allocator (`gthruster64/native/bigalloc.h`)

Takes over blocks of 2049 bytes to 4 MiB by swapping the Alloc/Realloc/Free/GetSize
vtable entries (slots 0/1, 2/3, 4/5, 8) in memory. Smaller and larger blocks stay with
the engine. tier0 has no direct calls to these functions, only vtable calls, so every
caller goes through the swapped entries.

- One reserved address range (176 GiB of address space, no memory), 44 size classes
  (4 per doubling), one 4 GiB span each. A block's class and size follow from its
  address: no headers, and "ours or the engine's" is one range check.
- Freed slots are reused last-in-first-out, one short lock per class.
- Slots of 64 KiB and more: at most 64 MiB of unused ones are kept; beyond that they
  are given back to the system. Slots under 64 KiB are kept for reuse (their peak).
- An engine block passed to Realloc stays an engine block.
- Once installed it cannot be removed (blocks of ours stay alive), so the module must
  stay loaded.

Offline results, ns per alloc+free through the engine's own vtable:

| Test | Before, 1 / 4 / 8 threads | After, 1 / 4 / 8 threads |
|---|---|---|
| 16-64 B | 20 / 224 / 508 | 22 / 170 / 452 (unchanged path) |
| 512-2048 B | 86 / 238 / 418 | 61 / 230 / 343 (unchanged path) |
| 4-256 KB | 1224 / 12007 / 39451 | 65 / 338 / 736 |
| 1-8 MB | 15048 / 55082 / 104021 | 14228 / 64041 / 131406 |

Blocks of 4-256 KB get about 19 times faster on one thread and 35-54 times faster with
4-8 threads. Blocks over 1 MB do not improve: the test's working set exceeds the 64 MiB
budget, so they are given back and fetched again like the Windows heap does, and
everything over 4 MiB still goes to the engine.

Tests (allocbench, all pass): size classes for every size, ownership/GetSize/alignment
at the borders, Realloc across the engine/ours borders, 8 threads passing 1.2 million
stamped blocks to each other, and the give-back budget.

Not done: it is not wired into the in-game module, and it has not run in the game. The
benchmark touches two bytes per block; real code fills the block, so the gain in a real
load is smaller than these ratios.
