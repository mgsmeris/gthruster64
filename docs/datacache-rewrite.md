# B2: our own datacache.dll

Design for a drop-in replacement of GMod x64's `bin\win64\datacache.dll` (483,664 bytes). Same file name, same three interfaces,
same slot numbers; a different inside, built so that models, collision and animation load asynchronously. The code standard is
`CODING_STANDARD.md`; it applies to everything below.

Sources: `docs/gmod-datacache.md` (stock DLL, cited as **DC**), `docs/gmod-studiorender.md` (**SR**), `docs/studiorender-rewrite.md` (A3),
`docs/materialsystem-rewrite.md` (A2), `docs/fs-rewrite.md` and `docs/gmod-filesystem.md` (B1), `docs/loading-pipeline.md`, `docs/scouting-notes.md`
("model-build"), `docs/bone-setup-design.md`, `core/g64core.h`, and the SDK headers `imdlcache.h`, `idatacache.h`, `studio.h`, `optimize.h`, `vphysics_interface.h`,
`filesystem.h`. The SDK has headers only for this module, no `mdlcache.cpp`. Labels: **observed**, **inferred**, **target**, **unknown** (section 7).

## 0. Goals and how this design serves them

| Goal | What delivers it |
|---|---|
| Models, collision and animation async by design | Every data type is a state machine fed by B1 requests and worker jobs (2.3); no file read or decode runs on the game thread except the two bounded cases D1 and D2 (2.5) |
| Files through B1, decode on jobs, GPU data via A2/A3 | B1 `AsyncReadMultiple` with a completion callback that submits the decode job; A3's `PrepareModel`/`FinishModel` for the GPU side (4.3) |
| A stand-in until ready; a first use never freezes a frame | Per-type contract table (3.1): null for mesh, vertex and animation data (callers tolerate it, DC/scouting), a ready-before-return bounded wait only where the API demands data |
| Lua and the engine see "same results, new timing" | Settled comparison in the conformance harness (5.2): after the data is ready, every returned structure equals stock byte for byte; first-answer timing is the only permitted difference, and it is listed |
| 2x average FPS and lows, no frame over 50 ms after load, loading never freezes the window | B2's share is the model hitches: stock measured 40 ms average and 151 ms worst per model hardware build, up to 1,215 ms worst frame in the 13 Dec spawn session (scouting-notes), and the model part of the 22-28 s join frame (loading-pipeline). Targets in section 6 phase 6 |

Observed stock facts this design starts from: the DLL starts no threads (DC 3.1); stock default is **synchronous** (`mod_load_*_async` = 0, every getter blocks); the .vvd/.vtx decode, `LoadModel`, mesh fill and material lookups run on the game thread inside the getter
that first needs them (scouting, model-build); a model needs at least two polls in async mode because `LoadHardwareData` first requires vertex data; there is a per-frame pump (`MarkFrame` -> `10FA0`); collision creation at model load must stay synchronous (engine call `GetVCollideEx` at 123D96).

## 1. Scope: what we serve and who calls it

### 1.1 Exports and interfaces served

Exports (DC 1.1): `CreateInterface` and the data export `cvar` (8 bytes). Nothing else.

| Interface | Object | Slots | Notes |
|---|---|---|---|
| `VDataCache003` | `DataCache` | 15 = IAppSystem 5 + 10 `IDataCache` (SDK order, DC 2.1) | `AddSection`/`RemoveSection` are used by `MDLCache` for `ModelData`, `ModelMesh`, `AnimBlock`; other callers unknown (Q8) |
| `MDLCache004` | `MdlCache` | **46** = SDK 45 plus the GMod slot 12 `GetVCollide(handle, float scale)`; `GetVCollideEx` (slot 30) takes a 4th float argument (DC 2.2) | the main interface |
| `VStudioDataCache005` | the same object at +16 (or a second object with the same vtable) | 7: IAppSystem thunks `this-16`, `VerifyHeaders`, `CacheVertexData` | only studiorender asks for it (DC 5) |
| `G64DataCache001` | **ours**, 4.5 | n/a | prefetch, idle wait, statistics for the in-game module and A3 |

`IDataCacheClient` at object +24 (2 slots) is internal: handed to `AddSection` as the client of our three sections. `IMDLCacheNotify` is implemented by the engine and called by us (`OnDataLoaded`, `OnDataUnloaded`).

### 1.2 Interfaces we request (DC 4)

Required for `Connect` to succeed (DC 4): `MaterialSystemHardwareConfig012` (A2), `VPhysicsCollision007` (vphysics), `VStudioRender025` (A3), `VMaterialSystem080` (A2). Used: `VEngineCvar004`, `VFileSystem022` (B1),
`QueuedLoaderVersion004` (null tolerated, stock does not check it), `G64MaterialSystem001` and `G64StudioRender001` (optional; absent means the synchronous mode of 2.6).
Not requested (connected but never called in stock, DC 4): input, network, DebugTextureInfo, VBAllocTracker, ColorCorrection, VP4, VMDLLIB, all VGUI, DmeMakeFileUtils, SoundEmitter, VTEX.

### 1.3 Callers (DC 5; minimums, the scan misses member-pointer calls)

- **engine.dll**: `FindMDL`(6), `AddRef/Release/GetRef`, `GetStudioHdr`(10, 21 sites), `GetHardwareData`(11, 12 sites, all null-tolerant), `GetVertexData`(17, 3 sites, null-tolerant), `GetVirtualModel`(15), `TouchAllData`(18, from `Studio_LoadModel` 122814),
  `BeginLock/EndLock`(26, 27), `FinishPendingLoads`(29, at level transition 101C6D, blocking by contract), `GetVCollideEx`(30, 123D96), `LockStudioHdr/UnlockStudioHdr`(41, 42), `MarkFrame`(45), map load calls (34, 35).
- **client.dll**: `AddRef`, `Release`, `GetStudioHdr`, `GetHardwareData` (two sites store it without an immediate test, EFB19 and 53B0DF; unresolved, Q3), `Lock/UnlockStudioHdr`.
- **server.dll**: connects, no direct call found (Q7); the server side also needs collision and headers (listen servers share the process).
- **studiorender.dll (A3)**: `VStudioDataCache005::CacheVertexData`, `MDLCache` slots 10, 11.
- **launcher.dll**: creates the object and drives `Connect/Init/Shutdown` in list order. Bone workers (`bones.h`) call getters on worker threads under `BeginLock` (bone-setup-design): the thread contract of 2.4 is written for them.

## 2. Architecture

### 2.1 Files

New directory `gthruster64/native/dc/`; one target `dc.vcxproj`. Imports KERNEL32 and tier0 (as stock; no vstdlib); `g64core.dll` by full path.

| Module | Files | Responsibility |
|---|---|---|
| Entry | `dc_main.cpp`, `dc_factory.cpp` | `CreateInterface`, `InterfaceReg`, `cvar`, `Connect/Init/Shutdown` order, `DllMain` (no work) |
| Layout headers | `gmod/imdlcache_gmod.h`, `gmod/studio_gmod.h` | 46-slot `IMDLCache`, GMod-layout `studiohdr_t` and friends (shared with A3's header) |
| Handles | `entry.h`, `entry_table.cpp` | `MDLHandle_t` table, name hash, per-entry state words |
| Interface | `mdlcache.cpp`, `studio_data_cache.cpp`, `data_cache.cpp` | the 46 + 7 + 15 slots, thin over the pieces below |
| Loaders | `load_header.cpp`, `load_vertex.cpp`, `load_mesh.cpp`, `load_anim.cpp`, `load_collision.cpp` | one state machine per data type (2.3) |
| Decode | `lzma.cpp`, `vvd_fixup.cpp`, `vtx_check.cpp`, `studio_convert.cpp` | LZMA, vvd fixup flattening, vtx validation, header version conversion; pure functions, run on workers |
| Virtual model | `virtual_model.cpp`, `autoplay.cpp` | include graph, merged lists, invalidation (3.5) |
| Scheduling | `pump.cpp`, `budget.cpp`, `evict.cpp` | per-frame pump, game-thread budget, LRU and epoch freeing |
| Warm list | `warm_list.cpp` | persisted per-map model list, prefetch (phase 5) |
| Extension | `ext_interface.cpp`, `cvars.cpp` | `G64DataCache001`; every ConVar of DC 3.1 (`mod_*`, `datacachesize`) |

Tests: `dc12test.cpp` (layouts, decoders, corpus), `dc_stress.cpp` (delays, cancel, eviction races), built by `build-tests.cmd`.

### 2.2 Ownership and lifetimes

- `Entry` (indexed by `MDLHandle_t`, a `u16`, `0xFFFF` invalid): created by `FindMDL`, lives until `Flush(MDLCACHE_FLUSH_ALL)` with refcount 0 or `Shutdown`; the handle for a name never changes while the entry lives (the engine stores handles).
  Each data type has an atomic state word and a pointer to an immutable `Block`.
- `Block`: header (type, size, generation tag, last-use frame, lock count) and payload, allocated through tier0 `g_pMemAlloc` (so the in-game allocator applies). **Written once by a worker, published with a release store of its pointer, never modified.**
  Pointers handed to callers (`studiohdr_t*`, `vertexFileHeader_t*`, `studiohwdata_t*`, `vcollide_t*`, anim block bytes, `virtualmodel_t*`) point into blocks and stay valid until the epoch rule frees them.
- **Epoch rule**: a block is freed when (a) it is evicted or flushed, (b) its lock count is zero (`BeginLock`/`LockStudioHdr`), and (c) the frame counter has advanced twice since its last getter hit. Frame counters are the values behind
  `GetFrameUnlockCounterPtr(type)` (slot 40) and the old `GetFrameUnlockCounterPtrOLD` (slot 28); they advance in `MarkFrame` and `EndLock`. A3 and A2 add their own pins on top (A3 2.2.1); `OnDataUnloaded` is delivered before the free, as stock (DC 3.3).
- Read buffers come from B1's `AllocOptimalReadBuffer` (4096-aligned) and go back with `FreeOptimalReadBuffer` once decoded; decoded blocks never alias a read buffer.

### 2.3 The state machines (one per data type, `MDLCacheDataType_t` 0-5)

```
Absent --request--> Reading --B1 callback--> Decoding (job) --> [Building (A3 prepare job)] --> Finishing (game thread, budgeted) --> Ready
                         \--read error / bad data / cancel--> Failed (sticky flag as stock: 0x10 vertex, 8 hardware, logged once)
```

| Type | Reads (B1) | Worker work | Game-thread work | Ready means |
|---|---|---|---|---|
| 0 studiohdr | one `ReadFile` of `models/<name>` at `FindMDL` (D1) | validate id/version/length, version conversion (`studio_convert.cpp`), fixups stock applies (Q1), include list | register notify | `GetStudioHdr` non-null |
| 5 vertexes (.vvd) | `AsyncReadMultiple` flags 1 (ALLOCNOFREE), priority from caller | LZMA if `lzma_header_t` present, id/version/checksum vs header, **fixup flattening** to the layout callers read | none | `GetVertexData` non-null |
| 1 hardware data (.vtx) | `.dx90.vtx` / `.dx80.vtx` / `.sw.vtx` by DX level (hwconfig slot 32: 90, 80, else), read **in parallel with the .vvd** (stock reads it only after the vertexes arrived) | LZMA, version-7 and checksum check, then A3 `PrepareModel` | A3 `FinishModel` within the frame budget (2.5) | `GetHardwareData` non-null |
| 2 vcollide (.phy) | read starts at `FindMDL` (before the header read returns) | decompress; `IPhysicsCollision::VCollideLoad` on a worker if Q5 allows, else game thread (budgeted) | `VCollideLoad` when Q5 forbids workers | `GetVCollideEx` non-null |
| 3 anim blocks (.ani) | ranged read `[datastart, dataend)` per block | LZMA if compressed | none | `GetAnimBlock` non-null |
| 4 virtual model | none (needs the include headers) | merge lists (3.5) | none | `GetVirtualModel` non-null |

Dependencies: 1 needs 5 and the header; 4 needs the header of every include (read in parallel, type 0 of each include at `G64_LOAD`); the mesh request is made at **`TouchAllData`** (the engine calls it right after `FindMDL`, scouting 8), where stock and ours both start everything without waiting.

Jobs run at the A2 priority classes (`g64core.h`): `G64_FRAME` for data a caller waits for this frame (D2, D3), `G64_LOAD` for any model the engine asked for (its first `TouchAllData`, an anim block requested by bone setup), `G64_STREAM` for warm-list prefetch.
The B1 callback runs on the thread that completed the read; it only submits the decode job and stores the read result (no decode, no allocation of model data, no locks beyond the job queue).

### 2.4 Threads and the thread contract

| Thread | Does |
|---|---|
| Game thread | all slots, `FindMDL`'s header read (D1), the finish step of each build (`FinishModel`, budgeted), notifications (`OnDataLoaded/Unloaded`), `MarkFrame` pump, eviction decisions |
| Job workers | decode, LZMA, fixups, merge, A3 prepare, optionally `VCollideLoad` (Q5) |
| Bone and other worker threads (callers) | `GetStudioHdr`, `GetAnimBlock`, `GetVirtualModel`, `GetHardwareData`, `GetVertexData`: **lock-free fast path** (an acquire load of the state word and the block pointer); a miss on a worker that holds `BeginLock` takes the same bounded synchronous read as D5. `FindMDL`, `Flush`, `Release` of the last reference, `SetCacheNotify`: game thread only (asserted in debug builds) |

Stock `ProcessPendingAsync` returns -1 off the main thread and takes the cache mutex at +0xD0 (scouting): ours replaces both with per-entry state words and one `SRWLOCK` over the name table (taken by `FindMDL` only; a lookup of an existing name is a lock-free read of an immutable snapshot, the pattern of B1's search paths).

### 2.5 Synchronisation points and budgets

| # | Point | Why | Control |
|---|---|---|---|
| D1 | `FindMDL` of a name not yet in the table reads the header at once | `GetStudioHdr` is demanded by the caller immediately (engine 123BA9); a stand-in header would give Lua wrong bone, sequence and bodygroup counts | one exact-size `ReadFile` through B1's lookup cache (B1 knows the size from the VPK entry or the file); counted and timed per call; the warm list (phase 5) turns most into hits. Not removable; bounded by file size |
| D2 | `GetVCollideEx(handle, synchronousLoad = true)` while the .phy job is unfinished | physics creation at spawn needs the shape (scouting; engine calls at 123D96) | `G64Core::Wait(counter, G64_FRAME)` with help, i.e. only the remaining job time, and the read started before D1 returned. With `synchronousLoad = false` it returns null while pending |
| D3 | `GetVirtualModel` while the merge job is unfinished | engine uses it immediately (122710) | the job is started at `FindMDL`, so it runs while the engine does other work; remaining time is waited with help |
| D4 | `FinishPendingLoads` | engine calls it at a level transition (101C6D) and expects everything loaded | `Wait` on every pending counter with help, in slices of 100 ms, plus an optional idle callback (`G64DataCache001::SetIdleCallback`) the in-game module uses to keep the window alive; never called in play |
| D5 | a worker-thread getter that misses | stock would read synchronously too | same bounded read, counted |
| D6 | `Flush(..., MDLCACHE_FLUSH_IGNORELOCK)` and `Shutdown` | stock frees at once | epoch drain; in-flight reads are aborted (`AsyncAbort`) and their jobs cancelled by generation tag |

Budgets: the finish step runs inside `MarkFrame` and the getters, at most **1.0 ms** per frame in play and **4 ms** between `BeginMapLoad` (slot 34) and `EndMapLoad` (35) (targets; they follow A2 4.6's rule that work over budget is carried to the next frame).
The notify delivery is one pass per frame. A model whose finish does not fit stays `Finishing` and its getter keeps returning null. Counters in the 10 s log: D1-D6 counts and maxima, queue depths, finish time per frame, bytes in flight.

### 2.6 Modes

- `dc_mode` 2 (default): everything above. `dc_mode` 0: every getter completes its load inline on the calling thread (jobs run through `Wait`), the stock shape and the debug mode of the offline tests; it is also the automatic mode when A3 lacks `G64StudioRender001` (stock studiorender loaded) or B1 lacks `AsyncReadMultiple` callbacks.
- `SetAsyncLoad(type, false)` is honoured for that type (the caller asked for blocking: mode-0 behaviour for the type); `GetAsyncLoad` returns the stored value, default **true** for types 1, 3, 5 and for 2 only when called with `synchronousLoad = false`. Stock defaults to false (DC 3.1): this is the one visible difference of slot 32 and the harness lists it.

## 3. Data layouts and the contract per getter

### 3.1 Per getter: result and timing (the "same results, new timing" table)

| Slot | Result when ready | While pending |
|---|---|---|
| 10 `GetStudioHdr` | the header block, GMod layout (3.2) | never pending: D1 |
| 11 `GetHardwareData` | `studiohwdata_t*` built by A3 (A3 3.1) | **null** (all 12 engine sites test; client sites: A3's `DrawModel` returns early on null; Q3) |
| 17 `GetVertexData` | flattened `vertexFileHeader_t*` | null (3 engine sites tolerate) |
| 14 `GetAnimBlock` | pointer to the block's bytes | null; engine treats a missing block as no animation data (the stock async behaviour); first frames of a model whose blocks are not yet in show its rest pose. Blocks of models in the warm list and of every include are requested at `TouchAllData`, so the common player-animation include (`m_anm.mdl`: 1,563 animations, bone-setup-design) is resident from map load |
| 13 `GetVCollide`, 30 `GetVCollideEx` | `vcollide_t*` | sync=true: D2; sync=false: null |
| 15 `GetVirtualModel`, 25 `GetVirtualModelFast` | merged lists (3.5) | D3 |
| 16 `GetAutoplayList` | from the header and the virtual model | as 15 |
| 31 `GetVCollideSize` | collision size | as 30 sync |
| 39 `IsDataLoaded(handle, type)` | true when the state is `Ready` | false: **the honest way for a caller to ask**; unchanged semantics |
| 18 `TouchAllData` | starts everything (includes, anim blocks, vvd, vtx), returns at once | n/a |
| 29 `FinishPendingLoads` | D4 | n/a |
| 43 `PreloadModel(name)` | `FindMDL` + `TouchAllData` for the model, G64_STREAM | n/a |
| 45 `MarkFrame` | the pump (pump.cpp): deliver notifications, run finish steps within budget, advance frame counters, drain the epoch list | n/a |

Every other slot (5-9, 19-24, 26-28, 32-38, 40-42, 44) has stock semantics; their bodies are mostly state words and are in phase 2. Slot 21 `IsErrorModel` and 44 `ResetErrorModelStatus` keep the `models/error.mdl` convention (slot 24 returns that name for handle `0xFFFF`).

### 3.2 `studiohdr_t` and the on-disk strides

GMod keeps the 32-bit on-disk layout (SR 3.8): `mstudiomodel_t` 0x94, `mstudiomesh_t` 0x74, `studiohdr_t::studiohdr2index` at 0x190. `GetStudioHdr` returns **a pointer to the file's own bytes after the fixups stock applies**; callers (engine `CStudioHdr`, client) read it by offset. We compile no SDK struct that contains
pointer members; `dc/gmod/studio_gmod.h` is shared with A3's header and every field B2 touches (`id`, `version`, `length`, `checksum`, `numbones`, `numbodyparts`, `numincludemodels`, `includemodelindex`, `numanimblocks`, `animblockindex`, `numlocalseq`, flags) is read by a named offset constant with a bounds check.
Old versions (44-47) are converted exactly as stock does (Q1); a header that fails validation yields the error-model handle behaviour (`models/error.mdl` through `FindMDL` of the name), with the stock message.

### 3.3 .vvd after fixups

Stock `B280` decompresses, validates (id `IDSV`, version, checksum equal to the header's), applies the fixup table for the root LOD and stores a block whose `numFixups` is applied. Ours produces **the same flattened array and tangent block, at the same offsets** (`vertexDataStart`, `tangentDataStart`, `numLODVertexes[]`), so `GetVertexData` callers and A3 read identical bytes; the deep hash of 5.1 compares them.
A3's `PrepareModel` takes this block read-only.

### 3.4 `vcollide_t` and scaled collision

`GetVCollideEx(handle, sync, float scale)` (GMod's 4th argument, in xmm3): the per-scale list at entry +0x80/+0x90 in stock (DC 2.2) is private. Ours keeps a small vector of `{scale, vcollide_t*}` per entry; scale 1.0 is the loaded one; other scales are produced the way stock does it (Q4). `VCollideUnload` goes through `IPhysicsCollision` slot 37 on flush; `CollideSize` slot 17 for `GetVCollideSize`.

### 3.5 Virtual models and include invalidation

`virtualmodel_t` is a class with `CUtlVector` members and a `CThreadFastMutex`; its layout is what engine and client compile (`seq(i)`, `anim(i)`, `group(i)`, `iklock(i)`, the auto-play vectors). We build it with the SDK class definition compiled for x64 and check its `sizeof`/`offsetof` against the stock object's allocation size and the fields engine code reads (Q2).
Merging (the include walk, bone remap `boneMap`, `masterBone`, sequence/animation/pose/attachment/node/ik lock tables, `m_group[0]` as self) is a pure function of the include headers, run on a worker, output published as one block.

**Invalidation** (new, from bone-setup-design "Not covered"): each entry keeps the list of entries that include it. Loading a header again (or `Flush` of its studiohdr) marks every dependent's virtual model `Stale`: the next `GetVirtualModel` builds a new block, the old one waits for the epoch rule.
This closes the class of the 15 Dec crash (a virtual model built from the game's `m_anm.mdl` used with an addon's replacement) at the source instead of through `ik_lock_check`. `ik_lock_check` stays as a guard until the harness shows no stale list.

### 3.6 Sections, limits, eviction

`IDataCache` is implemented per `idatacache.h` (sections with `DataCacheLimits_t`, `Purge`, `Flush`, `OutputReport`) because other modules might add sections (Q8). `MdlCache` keeps its own accounting for `ModelData` (headers, virtual models, vcollide), `ModelMesh` (vertexes, hardware data) and `AnimBlock`,
reported through those three sections so `datacachesize` (default and units: Q6), `SetSize`, `GetStatus` and `OutputReport` read the same numbers. Eviction is LRU per section by last-use frame; never data locked, never data used in the current or previous frame; hardware data eviction calls A3 `UnloadModel` (deferred by A3's own pins).
A flush of a type goes through `OnDataUnloaded` before the free. A model loaded and then evicted is requested again by the next getter (state back to `Absent`), which with B1's cache is a hit.

**Added sections.** A section another module adds is a real cache (`CacheItems`, `data_cache.cpp`): the engine keeps its loaded sounds in one (DC 2.5). All added sections share one table, one least-recently-used list and one lock; the stock rules for limits, locks, frame locks and the client's notification are kept. They are held to `datacachesize` on their own, apart from the model data.

### 3.7 LZMA

One decoder in `lzma.cpp` (the public-domain LZMA algorithm, written to the standard, bounds-checked on both buffers), container `lzma_header_t {id 'LZMA', actualSize, lzmaSize, properties[5]}` as in `public/tier1/lzmaDecoder.h`. Output size comes from `actualSize` and must be below a cap (the file's own length bound); a
bad stream yields `LZMA Decompression failed (%i)` and the sticky failed flag as stock. Tested against LZMA streams from every compressed model in the VPKs and against stock output byte for byte.

## 4. How B2 plugs into B1, A2 and A3

### 4.1 B1 (`filesystem_stdio.dll`)

Slots used (DC 3.6): main 37 `AsyncReadMultiple`, 49 `AsyncFinish`, 50 `AsyncGetResult`, 51 `AsyncAbort`, 55 `AsyncRelease`, 85/86 `Alloc/FreeOptimalReadBuffer`, 102-106 and 111 (file cache, preload list), secondary 6 `Size`, 10 `FileExists`, 14 `ReadFile`. B1 implements all of these today except 102-106 and 111 (fs-rewrite "Slots not implemented yet"): **B2 phase 3 needs them or does not use them**. We do not use the file cache slots (their stock job is the loader queue binding); the warm list replaces them.
What we add: a **completion callback** on every request (`FileAsyncRequest_t.pfnCallback`; B1 runs it on the completing thread after storing the final status, the stock DLL before it, fs-rewrite "Asynchronous reads"), `priority` from the job class (B1's heap runs higher priority first), ranged reads for anim blocks (`nOffset/nBytes`), `AsyncAbort` for cancelled or flushed entries.
We never poll `AsyncGetResult` in the pump (stock polls); a callback that lands marks the entry and submits the decode job. Flags stay 1 (ALLOCNOFREE) / 5 so the semantics of B1's tests hold. Read errors end the type in `Failed` with the B1 status in the log line.
B1's workers are not jobs of the scheduler (fs-rewrite "Threads"), so a model burst competes with decode only for cores, never for scheduler slots.

### 4.2 Existence and names

`FileExists` for `.vtx` variants and `.phy` goes through B1's lookup cache; negative results are cached there (fs-rewrite "Caches"), which removes the stock re-probe of missing names. Name normalisation for the entry table: lower case, `\` to `/`, as stock `FindMDL` and the engine's model names; the name is stored once.

### 4.3 A3 (`G64StudioRender001`, A3 4.3)

For type 1 B2 calls `PrepareModel({hdr, vvd, vtx, rootLOD, name}, counter)` from the decode job, and `FinishModel(build, hwdata, budget)` from the pump. `Ready` publishes the `studiohwdata_t` into the entry and delivers `OnDataLoaded(MDLCACHE_STUDIOHWDATA, handle)` on the next pump.
`Flush`/`Release` of an entry with a running build calls `CancelModel`. On unload B2 calls `UnloadModel(hwdata)` and A3 defers the free. Without the extension B2 calls stock `LoadModel` inline (mode 0, the stock shape).

### 4.4 A2 (`G64MaterialSystem001`, A2 3.9)

When the header block is published, B2 asks A2 `PrefetchMaterial(name, G64_LOAD)` for every material name the model can use (the `$cdmaterials` directories joined with each texture name, the list stock builds in `63100`, observed in scouting), so A2 reads and parses the .vmt and starts texture headers on workers before A3's finish step calls `FindMaterial`.
Each model also registers `AddReleaseFunc/AddRestoreFunc` once per entry table (stock registers at `Connect`, DC 3.4): on release, hardware data is not rebuilt (A3's geometry is A2-owned); on restore nothing is needed.

### 4.5 `G64DataCache001` (ours)

`Prefetch(name, G64Priority)`, `GetStats(DcStats*)` (counts and maxima of D1-D6, loaded/pending per type, bytes), `SetIdleCallback(fn)` for D4, `WaitIdle(timeoutMs)` for tests. The in-game module's load summary (loading-pipeline "The summary") reads `GetStats`.

### 4.6 vphysics, QueuedLoader, the map load

`VCollideLoad/VCollideUnload/CollideSize` are the only calls into vphysics (DC 3.4). `QueuedLoaderVersion004` (a stock engine object): if present and `IsBatching()`, `PreloadModel` is deferred through `QueueDynamicLoadFunctor` as stock (DC 3.5, FC76/FC8A) because the engine's map-load batching expects it; semantics resolved in Q9 before phase 3 completes.
Map load: `BeginMapLoad` switches the finish budget to loading mode, `EndMapLoad` does not wait; the engine's own `FinishPendingLoads` at the next transition does.

## 5. Compatibility risks and the detectors that catch them

### 5.1 The conformance harness

Same shape as A2 7 and `conform/` (`trace.h`, `fstrace.h`, `fsreplay.*`, `thunks.asm`): a recording proxy between callers and the stock objects, a trace, a replay with a difference report, a self test with mutated fakes. Wrapped: `MDLCache004` (46), `VStudioDataCache005` (7), `VDataCache003` (15), `IMDLCacheNotify` (the callbacks into the engine),
and downstream `VFileSystem022` calls (names and ranges only), `IPhysicsCollision` (3 calls), `VStudioRender025` slots 10/11 (what we hand A3 and what comes back). **Deep hashing** of every returned structure, by type: `studiohdr_t` bytes (`length` bytes, with the fields that hold process addresses masked),
`vertexFileHeader_t` block, `studiohwdata_t` field walk (A3 5.1), `vcollide_t` (solids count, `pKeyValues` text, hash of each `pSolids` buffer), `virtualmodel_t` (every vector, element by element), anim block bytes, autoplay list.
Traces are recorded with stock in its default synchronous mode on five maps and three servers (the same sessions as A2/A3), plus an offline scripted scene (every model of the VPKs through `FindMDL`, `TouchAllData`, all getters).

### 5.2 Settled replay

Stock answers every getter at once; ours may answer null first. The replay therefore compares **after settling**: for each recorded call with a non-null stock result, the driver calls ours; if the type is allowed to be pending (1, 3, 5, and 2 with sync=false) and the answer is null it calls `WaitIdle` and asks again;
all other types must answer non-null on the first call. Then the deep hash must equal the stock hash. Recorded and reported separately: first-answer-null counts per type (the timing difference), the order of `OnDataLoaded/OnDataUnloaded` (per handle the same set; the global order may differ only where stock's order depends on the poll position), and the set of files opened (must be a subset of stock's; B1's trace).

### 5.3 Risks and detectors

| Risk | Detector |
|---|---|
| Slot index or count (46 slots, slot 12, the float in slots 12 and 30, the 7-slot thunks at -16) | `dc12test` layout asserts; trap-stub build; slot coverage matrix from traces: a called-but-unimplemented slot fails the replay |
| `studiohdr_t` fixups differ from stock (fields stock writes at load) | deep hash with address masking over every model in the VPKs and the workshop files we hold; a mismatch names the offset. Q1 lists what REA must read first |
| Callers get null where stock gave data (the new timing leaks) | the settled replay's "must answer on first call" classes; plus `engine/client` REA of the null handling at the 15 getter sites (scouting found 14 safe, 2 client sites open, Q3); the A3 early-out on null covers the client sites |
| Memory image of `vertexFileHeader_t`, `virtualmodel_t`, `vcollide_t` | deep hashes; `sizeof`/`offsetof` against stock allocation sizes for `virtualmodel_t`; poison-fill of unused bytes in debug builds |
| Stale and cross-model data (the 15 Dec crash class) | corpus scenes that load an include, then a replacement of it, then draw/bone-set the dependent; the include invalidation must give no stale list; `ik_lock_check` counters must stay zero |
| Races: eviction while a worker or A3 reads a block | epoch rule and generation tags; `dc_stress` evicts and flushes at random during replays, workers poisoned-free check at job start; the unload-while-drawn test shared with A3 |
| Thread contract: getters from bone workers | stress run with 6 threads calling getters under `BeginLock` while the game thread flushes; no lock acquisition in the fast path (counter asserted) |
| Cvar set missing (`mod_forcedata`, `mod_forcetouchdata` is the engine's, `mod_test_*`, `mod_trace_load`, `mod_lock_mdls_on_load`, `mod_load_fakestall`, `mod_load_showstall`, `datacachesize`) | census diff against stock (A2 3.10 method); `mod_forcedata` semantics (header-time forcing of includes and anim blocks, scouting 7) kept |
| Notification order (`OnDataLoaded` before observable data, `OnDataUnloaded` before free) | notify trace compared per handle; a test that asserts the getter already returns the data inside the callback |
| LZMA or vvd/vtx validation disagrees with stock | decoded-bytes equality over every compressed file; rejection equality: the corpus includes the checksum-mismatch and version-mismatch files and the stock message text |
| Prefetch changes behaviour | warm list affects only timing; the harness replays with and without it and compares settled results; files opened by prefetch must be in the stock set for that map |
| Startup order (`Connect` fails unless hwconfig, vphysics, studiorender, matsys answer) | init-order test with a fake host, including `Disconnect` then `Connect`; `Shutdown` with reads in flight |

Conformance runs offline; no test launches the game.

## 6. Phases

Sizes as in A2 8: new C++ lines, engineer-weeks. B2 phases 1-3 need only B1 and `g64core`; they do **not** wait for A2 or A3 (fakes stand in for studiorender and the material system). Phase 4 is the A3 integration point.

| # | Phase | Delivers | Offline test that ends it | Size |
|---|---|---|---|---|
| 1 | **Recording shim, layouts, census, REA.** Wrapped interfaces with deep hashers, `gmod/` headers, slot tables, cvar census, trace corpus from stock, REA of Q1-Q6, Q9 | slot tables, layouts, traces | self test with mutated fakes, each mutation reported on its own slot; corpus replays against the shim with 0 differences | 3.5 kLOC, 3 weeks |
| 2 | **Synchronous core (mode 0).** Handles, names, header with conversion and fixups, LZMA, vvd fixups, vtx checks, anim blocks, vcollide, virtual models and autoplay, user data, locks, flush, frame counters, sections and limits, notify, cvars; reads through B1 sync `ReadFile`/`AsyncReadMultiple` flag 5; a fake studiorender | a complete datacache in the stock shape | deep-hash equality on every model of the VPKs and the workshop files held; rejection files give the stock message; load time of the corpus against stock | 9 kLOC, 7 weeks |
| 3 | **Asynchronous engine (mode 2).** State machines, B1 callbacks and priorities, jobs, pump and budgets, cancel and abort, thread-safe getters, include invalidation, `TouchAllData`/`PreloadModel`/`FinishPendingLoads` semantics, `Set/GetAsyncLoad`, stats | async by design, with a fake studiorender and a delaying fake B1 | settled replay (5.2) over all traces; `dc_stress` (random delays 0-50 ms, cancel, evict, 6 getter threads, 1,000 frames); synthetic spawn scene of 200 models in one frame: the pump's finish time per frame stays within budget and no call outside D1-D6 waits | 5 kLOC, 5 weeks |
| 4 | **A3 and A2 handshake.** `PrepareModel/FinishModel/CancelModel` use, `PrefetchMaterial`, vcollide on workers if Q5 allows, `G64DataCache001`; needs A3 phase 5 and A2 3.9 | the whole model path off the game thread | end-to-end synthetic spawn through real A3 over A2 with a fake A1: no frame over 50 ms, models appear in readiness order, D1/D2 counted; pixels equal a mode 0 run | 2 kLOC, 3 weeks |
| 5 | **Warm list and prefetch.** Per-map list of models touched during the last load (`gthruster64\modeluse`, newest 20, like readahead), prefetch at `BeginMapLoad` at `G64_STREAM`, load statistics for the summary | first use of a known model is a cache hit | replay of a map load twice: second run D1 count falls to the models not in the list; settled results equal; time to all-ready against run 1 | 1.5 kLOC, 2 weeks |
| 6 | **Bring-up and gate.** Behind a switch `datacache_rewrite` (off until the checks pass); first in-game runs (the user runs the game, we log and fix) | | gate: model load scopes (`dc.d1`, `dc.finish`, `dc.wait`) in the slow-frame report against stock on the same maps; no frame over 50 ms after load on five maps; D4 duration at level transition against stock | 1 kLOC, 3 weeks plus in-game rounds |

Total about 22 kLOC and 23 engineer-weeks; phases 2 and 3 are sequential, 5 can run beside 4. Target (to be measured against stock in phase 2): the corpus load time through our decoders at most one half of stock on one core, because the same decode now also runs on all workers.

## 7. Open questions and how each is resolved

| # | Question | Resolution |
|---|---|---|
| Q1 | Exactly which fields of the header stock writes at load, the version conversion (44-47), `STUDIOHDR_FLAGS` set, anim block table handling (DC 7 item 5, scouting) | Phase 1 REA of `D550`/`117B0`/`10130` type 0 and the conversion call; deep-hash masks derived from the diff of stock output against the file |
| Q2 | Layout of the stock `virtualmodel_t` allocation and the `CUtlVector` element layouts as GMod compiled them | REA of `DE00` (`GetVirtualModel`) and the merge function (allocation size, vector offsets); compile the SDK class and compare `sizeof/offsetof`; deep hash |
| Q3 | Null handling at the two client sites `EFB19` and `53B0DF`, and of any site missed by the scan (DC 7 item 7, server.dll) | REA of the consumers of the stored pointer; the in-game trace of null returns on three servers (our own mode lists them); A3 returns early on null so the sites are safe if they only forward it |
| Q4 | How stock produces the per-scale `vcollide_t` for the float argument (slots 12, 30; DC 7 item 6) | REA of `D830`..`D8E3` and the engine call at 123D96 (argument), trace values of the float in play; scaled copies via `IPhysicsCollision` as stock does |
| Q5 | Is `IPhysicsCollision::VCollideLoad` safe on a worker thread, and is `CollideSize`? | REA of vphysics.dll's `VCollideLoad` for globals and allocators; stress test with parallel loads in the fake; default off (game thread, budgeted) until the answer is yes |
| Q6 | `datacachesize` default and units, section limits, eviction behaviour (DC 7 item 3) | REA of `AddSection` callers' limits (`DataCacheLimits_t` arguments at `E351`..); trace of `OutputReport` on a big map |
| Q7 | server.dll's real use of the cache | trace on a listen server through the shim; REA of the member-pointer calls |
| Q8 | Does any module besides `MdlCache` call `IDataCache::AddSection`; slot names of `IDataCacheSection` (DC 7 item 9) | shim trace of the `VDataCache003` calls; if none, the generic section implementation stays minimal |
| Q9 | The `QueuedLoader` contract: what `IsBatching`/`IsDynamic`/`QueueDynamicLoadFunctor` imply for models during map load (DC 3.5) | REA of the engine's `CQueuedLoader` methods and `FC76`/`FC8A`; trace of the calls during a join |
| Q10 | Behaviour of `mod_load_fakestall`/`mod_load_showstall` (DC 7 item 8) | REA of `10DC0`; implemented as log-only counters unless a script depends on them |
| Q11 | Where `ProcessPendingAsyncs` is called besides `MarkFrame`, and its effect on engine order | trace of call sites; the pump replicates the sites it finds |
| Q12 | Behaviour under a game update: every RVA here is for sha256 `1beacf16...a112` | the redirect loader's `G64TestedBuilds` check (commit 6296fe2) pins our DLL to tested builds; the stock binary is the oracle only for the build we recorded |

## 8. The three risks that could change the plan

1. **Null-while-pending leaks into a caller that assumes data (3.1, Q3).** Engine sites were read (14 of 16 safe); the client sites, server.dll, and third-party Lua-visible paths (`util.GetModelInfo`, model panels, ragdolls) were not all traced. A site that dereferences null is a crash, not a hitch.
   Defence: the settled replay classes, a stress mode that returns null on the first call for every type, and the fall-back that makes a type blocking for a specific caller by REA finding.
2. **Memory-image fidelity (3.2, 3.5, Q1, Q2).** `studiohdr_t` fixups, `vertexFileHeader_t` flattening and `virtualmodel_t` are read by offset by code we do not rebuild. One byte of difference (a flag stock sets, a vector element layout) changes behaviour in ways no interface trace shows. Defence: deep hashing over the whole corpus, but the corpus is
   the files we hold; a rare file shape is the residual risk.
3. **First-use bursts that cannot be made async (D1, D2).** A server that spawns dozens of never-seen models in one frame pays one header read and one collision wait per model, bounded per call but not per frame. The warm list helps only for models seen in the last load; the frame budget cannot defer a call the engine needs the result of.
   If the phase 4 trace shows such frames above 50 ms, the plan adds a header prefetch from the server's precache string table at signon, which needs an engine-side hook outside this DLL.

## 9. Phase 1 record: decisions and evidence

Code: `gthruster64/native/dc/`, built and tested by `build-dc.cmd` (`obj\dc\datacache.dll`, `obj\dctest.exe`). The DLL serves `MDLCache004`, `VStudioDataCache005` and `VDataCache003` as three separate objects (the stock DLL puts the studio and client interfaces at fixed offsets inside the MDLCache object; no caller depends on that), implements the IAppSystem slots, and reports every other slot once and returns 0. It exports `G64TestedBuilds` (`native\tested_builds.h`), which lists the game build this computer built and tested against (`dll-regroup.md`, "Build lock"); the loader serves it when `mod_datacache` and `mod_filesystem` are on.

### 9.1 Stock DLL offline (decision: yes, it loads)

The stock `datacache.dll` loads in a test process with `SetDllDirectoryA(bin\win64)` and `LOAD_WITH_ALTERED_SEARCH_PATH`. It needs fakes of `MaterialSystemHardwareConfig012` (slot 32 returns the DX level), `VPhysicsCollision007`, `VStudioRender025` and `VMaterialSystem080` (slots 44-47, called at Connect), a real `filesystem_stdio.dll` as `VFileSystem022` with the game's VPKs mounted as GAME, and a fake `QueuedLoaderVersion004` (slots 19 and 20, because stock PreloadModel does not null-check it). Connect order matters: only the `VDataCache003` object (RVA 5C000) is the primary app system and connects the tier libraries; `MDLCache004` and `VStudioDataCache005` must be connected after it. A copy of the DLL under another file name is a separate image with its own state; every replay and recording in the test runs on a fresh copy because a mutated result (a wrong handle) corrupts the image it ran on.

Stock behaviour found: `VDataCache003::SetOptions` (slot 6) loops over its sections without testing the index and runs off the list as soon as a section exists; the engine never calls it, so the scene does not either and our slot 6 is the only slot with no stock trace (see 9.6).

### 9.2 Layouts (Q1, Q2)

`gmod/studio_gmod.h` holds every offset and stride the engine reads, taken from the SDK and checked against the stock validator (`FUN_180015c50`). Checked against the stock DLL's memory on 119 real models (versions 44 to 48 from the GMod and HL2 VPKs): the header image the stock loader hands out is byte for byte what `buildStudioHeaderImage` (studio_convert.cpp) makes from the file:

- padding to 4 bytes and a 0x100 byte `studiohdr2_t` appended when `studiohdr2index` is 0 (default max eye deflection bits 0x3F5DB22D at +12), `length` grown by the same amount;
- `localToGlobal` of every flex controller set to -1;
- the SDK's version conversion to 48 (sections cleared below 46, zero frame fields cleared below 47);
- delta flexes converted from 16 bit floats to fixed point shorts (scale `1/4096`, or `flVertAnimFixedPointScale` when flag 0x200000 is set) when the file lacks `STUDIOHDR_FLAGS_FLEXES_CONVERTED`, then that flag set. These are the 12 byte runs at stride 16 that the first empirical comparison showed in older and flexed models: `mstudiovertanim_t`, 16 bytes, deltas at +4;
- the model handle stored as a 64 bit value at `studiohdr2index + 0x20`.

The flattened vertex data (`GetVertexData`) of 118 models equals `flattenVertexFile` (vvd_fixup.cpp: header, vertexes of the root LOD and below by fixup table, tangents after them when the DX level is above 79). Two stock images of the same model differ in no header byte, so the deep hasher needs no header masks yet; `deriveHeaderMasks` recomputes them on every run and the first process-address field (the virtual model pointer, offset 344, once built) will show up there. `virtualmodel_t` is 0x110 bytes with eight 0x20 byte vectors at 0x10..0xF0 (group entries 0xE8 bytes); `deep::virtualModel` hashes it element by element.

### 9.3 Recording shim and replay

`shim.h` wraps the three interfaces (and the engine's notify sink) with typed forwarders generated from one signature table (`SlotSig`), records every call into the conform trace container (interface numbers 4 MDLCache, 5 VStudioDataCache, 6 VDataCache, 7 notify) with deep observations of every returned pointer (header bytes, vertex data, hardware data with its LOD table, vcollide with a fake-solid hasher, virtual model, anim blocks, autoplay list, status and limits outputs). `replay.h` decodes the same table, maps recorded pointers to live ones and compares. The scene (`scenario.h`) runs the life cycle, every getter of 120 models (including the error model and a missing one), the data cache calls, the flushes and shutdown.

Results: 5048 calls recorded on a fresh stock image, replayed on another fresh stock image through the shim with 0 differences (4559 calls plus the notifications compared in order). Self test: each of the 32 result-bearing slots the scene calls is mutated in turn (bool negated, integer +1, string replaced, a byte or field of the observed image changed in a private copy) and the harness reports the first difference on that slot every time; the other 35 slots have no result to mutate.

### 9.4 Cvar census (fake ICvar)

Stock registers: `lzma_persistent_buffer`, `mod_load_showstall`, `mod_load_fakestall` (flag 0x4000), `mod_lock_mdls_on_load`, `mod_trace_load`, `mod_load_vcollide_async`, `mod_load_anims_async`, `mod_load_mesh_async` (flag 2), `mod_test_verts_not_available`, `mod_test_mesh_not_available`, `mod_test_not_available` (0x4000), `mod_forcedata` (2), `r_rootlod` (0x80), `datacachesize`, `mem_force_flush` (0x4000), `developer`, plus one entry with an empty name. It looks up one variable with `FindVar` (ICvar slot 33). Our build registers none of them yet.

### 9.5 Answers to the open questions

- **Q1** header fixups: 9.2. **Q2** virtual model: 9.2.
- **Q4** scaled vcollide: a per-entry list of scaled copies (vtable, refcount, scale, `vcollide_t`); the physics call that scales a solid (`FUN_180013bd0`) is not identified, the corpus calls scale 1.0 only; phase 3 must identify the physics slot before it implements the scaled path.
- **Q6** after Init the stock `GetStatus` reports limits max 64 MiB, unlimited items, 0 bytes in use; `FindSection` knows `ModelData`, `ModelMesh` and `AnimBlock` (not a vcollide section). `datacachesize` exists as a cvar.
- **Q9** PreloadModel: with a queued loader whose `IsDynamic` is false it returns false; with `IsDynamic` true and `IsBatching` true it queues missing types (models, vtx, vvd, phy) as jobs; with `IsDynamic` true and `IsBatching` false it logs "Late preload" and returns false.
- **Q3, Q5** not resolved in phase 1. Q5 (is `VCollideLoad` safe off the game thread): default stays "game thread, budgeted" until a vphysics disassembly says otherwise.

### 9.6 Known limits of the phase 1 test

`SetOptions` is the one slot the scene cannot call on stock (9.1). The 35 slots without a result (void slots) are covered by the argument and notification comparison only. The REA session used for the disassembly is shared with other agents; every batch re-opened `datacache.dll` and checked the subject hash because some answers came back from `materialsystem.dll`.

## 10. Phase 2 and 3 record: loaders and async state machines

Code: `gthruster64/native/dc/` (`mdl_cache.*` handles, headers and virtual models; `loaders.cpp` the per-type loads; `virtual_model.*`; `lzma.*`; `cvars.*`; `data_cache.*`; `fs_client.h`). Built by `native/build-dc.cmd`, which also builds the job core and runs `dctest`.

### 10.1 What runs

- Header: read at once with a synchronous read (flag 5), converted to the in-memory layout, then the virtual model is built when the model has includes. The data load notification for type 0 fires inside that call, as in the stock DLL.
- Vertex, hardware, collision and animation block data: one job per type and handle. The read goes through the main file system object (`AsyncReadMultiple`, then `AsyncGetResult`, `AsyncFinish`, `AsyncAbort`, `AsyncRelease`, `FreeOptimalReadBuffer`). The read callback and the stored control handle are two arrivals; the second one submits the decode (LZMA, validation, vertex file flattening) to the job core. The game thread finishes the job in `pump` (studiorender `LoadModel`, vphysics `VCollideLoad`, notification) within a 1 ms frame budget, 4 ms during a map load. Per handle the hardware data finishes after the vertex data and the collision set after the hardware data, so the notification order is the stock one.
- Without `gthruster64_core.dll` (or with `G64_DC_MODE=0`) every load runs synchronously on the calling thread.
- Getters: sync getters wait for their job; async getters answer null while the job is pending. Off the game thread a getter only returns finished data.
- Cvars: the 15 stock cvars as x64 `ConVar` objects registered through the engine's `ICvar`. The async ones default to 1.

### 10.2 Behaviour taken from the stock DLL by replay (0 differences in both modes)

- `QueryInterface("VDataCache003")` answers only on the data cache object.
- The hardware data of a model whose vertex file has a single level is null (stock refuses it); the load notification for type 1 fires whenever the vertex file loaded, not when the mesh was built.
- A model included by another reports its collision set as loaded without loading it.
- `GetVCollideSize` is true for a model without a collision set (size 0) and false for the error model; the size is the sum of the solids plus the key values text.
- A missing model is served the error model's header, read from file without taking a handle.
- `GetAsyncLoad`/`SetAsyncLoad` and `DataCache::Flush`/`GetStatus` are compared by neither side: our async defaults differ on purpose, and the stock accounting ends with negative locked counts (`GetStatus` after the scene: locked bytes 4251884527, locked items 4294966674).

### 10.3 Known limits

- A getter that misses on a worker thread returns null (D5).
- The data cache reads through `g64stream.dll` (`docs/g64stream.md`) with the file lookup of our `filesystem_stdio.dll` (`G64StreamResolver001`, found with `QueryInterface` on the file system object). A file system that is not ours has no resolver and `Connect` fails.
- A flush cancels a pending read (`Cancel`): the stream runs the decode stage once whatever became of the read, the stage skips a cancelled job, and the job is freed with the others. Header, side-file and error-model reads that the caller needs at once are blocking stream reads (`BlockingRead`).
- Animation blocks: each entry publishes an immutable `AnimTable` (count and slots) through an atomic pointer. A header flush or a new header withdraws the table and retires it; `drainRetired` frees it after `kRetireFrames` frames and only once the entry's reader count (`animReaders`, raised by `readyAnimBlock` for the length of a lookup) is zero. Before this a flush freed the slot array under a worker that was reading it. dctest runs four threads fetching blocks of the corpus models that have them (7 of 120) while the game thread flushes and reloads their headers.
- Eviction under locks: header locks (`LockStudioHdr`) no longer count in the `BeginLock` depth. The engine holds a header lock for the life of an entity, and with them counted the budget was never enforced while any entity existed. A header is never evicted, so its lock protects nothing else. Inside a `BeginLock` bracket vertex files and animation blocks are still evicted (their bytes are retired, freed two frames on and after the last bracket); hardware meshes, which the renderer frees at once, wait, and `EndLock` runs the eviction that was deferred. dctest holds 24 header locks with a 1 MiB budget and checks evictions happen and the mesh stays inside a bracket.
- No corpus model shares an included model's collision set (stock flag 0x20), so that path (`collision.cpp`, `publishBorrowedCollision`) follows the decompile of `UnserializeVCollide` and is not exercised against stock.
- `DataCache::Flush` and `Purge` do not yet drive the budget; only the per-frame `enforceBudget` evicts.
- `ConVar` code: one copy shared by every DLL we build, `gamesdk/convar.*` and `gamesdk/console_interface.h` (the x64 ICvar).

## 10.4 Phases 4 and 5 and the open risks of phase 2: record

Code: `convar` objects (`cvars.*` on `gamesdk/convar.*`), `collision.cpp`, `scaled_collide.*`, `material_names.*`, `warm_list.*`, `budget.cpp`, `ext_interface.*`, `load_job.h`, `gmod/g64_ext.h`. `dctest` (393 checks, 0 failures; replay 5159 calls and the rule scenes 4994 calls, 0 differences on a second stock image, our DLL synchronous and asynchronous).

**ConVar layout.** Our 15 variables are `g64ms::ConVar` objects (0x80 bytes, vtable of 18 slots, `IConVar` sub-object with 5 slots at +0x30). `testConVarLayout` loads the stock DLL against a fake `ICvar` that keeps the registered objects, and compares per variable: both vtable slot counts, parent pointer, flags, name, default and current string, int and float value, has-min/max, the change callback, `IsCommand`/`IsFlagSet`/`GetName`/`GetFlags`, the state after `SetValue(int)`, `SetValue(float)` and `SetValue(string)` through the sub-object, and `SetOverrideString` at +0x78. Differences found and fixed: `mod_forcedata` defaults to 1; `datacachesize` defaults to 64 (min 32, max 512) and has a change callback (stock RVA 6420, which sets the cache size when the megabyte count changed); the x64 setters print a whole number with `%d` and anything else with `%f` (the SDK always prints `%f`). The three async switches keep their default of 1 on purpose and are exempt from the default comparison.

**Hardware data refusal (read from `FUN_b5e0`, `f000`, `d380`).** The rule `numLods > rootLod + 1` was an artifact: the fake renderer's `LoadModel` returned void, so the result byte was garbage. Stock refuses (null getter, entry flag 8) a model with no body parts (`hdr+0xE8` is 0, no file read), without vertex data, with a `.vtx` of another version or checksum, when `IStudioRender::LoadModel` returns false, and when the loaded data has no studio meshes. `settle` follows this and unloads a mesh it then rejects. `scene::rules` runs every corpus model with a renderer that refuses odd checksums (51 of 119 refused): 0 differences against stock in both modes.

**Collision sharing (read from `UnserializeVCollide`, stock 14e90).** The error model is never loaded. Otherwise the model walks its virtual model's groups 1..n-1: for each included model whose set is not loaded it loads that set first, and the first included set with solids is borrowed by the model (flag 0x20, its own `.phy` is not read). A set that was tried counts as loaded (flag 2) even with 0 solids; a borrowed set does not. `collision.cpp` runs this as a job with no file that advances as the included models settle; a flush of the lender takes its borrowers' sets with it. `GetVCollideSize` loads nothing, is false (size 0) for a set that is not loaded and adds the scaled copies (stock `dbd9`).

**Scaled collision (Q4).** `GetVCollideEx` with a scale above 0 and not 1 returns a per-scale copy of the set built the way stock `13bd0` does: query model of each solid, every triangle's vertices times the scale, `ConvexFromVerts` per convex, `ConvertConvexToCollide`. The copy is a 0x30 byte `CStudioVCollide` allocated with tier0's allocator (found as `g_pMemAlloc` in `tier0.dll`), kept until the model's set is unloaded, then released through `VCollideUnload`. The scene calls scales 2, 0.5, 2 again, 0 and -3: 0 differences against stock including the solid hashes of the rebuilt solids.

**Phase 4, the hand-off.** With `G64StudioRender001` from the factory, the hardware mesh is built in two steps: `PrepareModel` on the game thread once the `.vtx` is decoded and the vertex file is ready, `FinishModel` every pump within the frame budget (`Pending` leaves the getter at null), `CancelModel` when the data is flushed or evicted. With `G64MaterialSystem001`, `PrefetchMaterial` is called for every material name of a header when it is published (`materialNames`: texture names joined with the cd texture paths; `oildrum001` yields `models/props_c17/oildrum001`, which resolves to a `.vmt` on disk). `G64DataCache001` is served by `CreateInterface`: `Prefetch`, `GetStats` (sync points D1 to D6, loaded and pending per type, bytes per section, evictions, prefetch and build counters), `SetIdleCallback`, `WaitIdle`, `SetMapName`, `SetWarmListDirectory`. Tests: with fake extensions the hardware getter answers null while a build is pending and the same models have a mesh after `FinishPendingLoads` as without the extension; a build that never finishes is cancelled by the flush (counts equal); a failed build leaves null.

**Stand-in policy.** Decided: no placeholder. A pending type answers null, as in the stock asynchronous mode; the callers that dereference are the ones traced in section 8, and the sync getters wait. A placeholder box would need the renderer to draw something it cannot know to be wrong and would be hash-visible to every caller.

**Budget (3.6).** The accounted bytes of the hardware data (the `.vtx` size stands for the renderer's footprint) and animation blocks are held to `datacachesize` (default 64 MB, `VDataCache003::SetSize`). Once per frame the least recently used blocks go: never while a lock is held, never when used in this or the previous frame, a vertex file only when its mesh is gone, never headers or collision sets. Evicted data is loaded again by the next getter. Test: a 64 KB cache over 40 models evicts nothing under a lock, 78 blocks after it, and the models answer as before when asked again.

**Phase 5, the warm list.** Between `BeginMapLoad` and `EndMapLoad` the names the engine asks `FindMDL` for (included models too) are recorded in order and written to `gthruster64\modeluse\<map>.gmu` (text, header line `G64MODELUSE 1`, one name per line; newest 20 lists kept; directory beside the game folder unless `SetWarmListDirectory` says otherwise, map from `SetMapName` because the engine passes none). At the next `BeginMapLoad` of that map the names are queued and read ahead at `G64_STREAM` priority inside the pump's budget. Test: first load 50 models (30 asked directly, 20 included), second load reads 50 ahead, the engine's own header requests wait for 0 reads (D1 0 against 50), 50 requested, 30 used.

