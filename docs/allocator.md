# The engine's memory allocator (tier0.dll)

Findings from the shipped tier0.dll (December 2026 build) and an offline benchmark
(`perpscope/native/allocbench.cpp`, loads tier0.dll outside the game, patches nothing).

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

## Candidate fix

Route blocks over 2048 bytes to a modern allocator with per-thread caches (mimalloc or
our own size-class cache) by swapping the three vtable slots in memory; keep the
engine's small-block heap, and keep `Free`/`Realloc` able to tell whose block it is.
