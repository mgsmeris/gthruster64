# Our own map and server load (`engine_load`, plan step B3)

Addresses are RVAs in the December 2026 build (engine.dll sha256 `f65f5e99...52a1d`). "Read" means the
pseudo code was read in this pass; "known" means it comes from `docs/loading-pipeline.md` or the
code that already hooks it. Times are from `gthruster64-dll.log` of 16 Dec 2026, map `rp_paralake_city_v6`
on a server (22.5 s load; 5.8 s `PrecacheLighting`, 3.0 s `Mod_LoadLighting`, 2.2 s material reload).

## 1. The map of the load

### Client joins a server (game thread, inside one network message)

| Step | Where | State |
|---|---|---|
| `CClientState::SetSignonState` (log "start %i" / "end %i") | engine B2950 | known |
| Signon 2: server info, string tables, downloads | engine 9BFA0 repaints every 200 ms | known |
| Signon 3: `Map_LoadModel` (below) | engine 11D600 | read |
| `StaticPropMgr` set up from the game lump, then `CStaticPropMgr::PrecacheLighting` | engine 224CA0 (virtual: no direct caller, called through the static prop manager's vtable) | read |
| Server content, client info, signon data | | known |
| Client Lua start: scripts, gamemode, entities (`FindAndRunScript`, lua_shared vtable 8D8C8 slot 97) | | known |
| `UncacheAllMaterials` then `CacheUsedMaterials` | materialsystem 249F0 and 18CC0 (vtable B0960 slots 0x208 and 0x218), asked for by client.dll "7DE10" | known |
| Connected, ready | | known |

A listen server runs `SV_SpawnServer(%s)` (engine 1687A3 inside it, read: it logs, calls
`StaticPropMgr()->LevelShutdown()`, `Host_FreeToLowMark`, the map load, then "SV_SpawnServer -- Finished") before the same client steps.

### `Map_LoadModel` (engine 11D600, read)

One function on the game thread, `this` = the model loader, argument 2 = the world model. The engine logs
each step with `COM_TimestampedLog` (import slot 398C30, hooked by `loadscreen.h`). In order:

`Map_CheckForHDR` (11D370) - `CM_LoadMap` (189E40, the collision BSP data: `CollisionBSPData_LoadDispInfo` 0.9 s is in it) -
`Mod_LoadVertices` (121C30) - `Mod_LoadEdges` (lump 12) - `Mod_LoadSurfedges` (lump 13) - `Mod_LoadPlanes` -
`Mod_LoadOcclusion` (121210) - `Mod_LoadTexdata` - `Mod_LoadTexinfo` (121970) - **`Mod_LoadLighting`** (lump 8, or 53 when HDR) -
`Mod_LoadPrimitives` (25) - `Mod_LoadPrimVerts` (1214E0) - `Mod_LoadPrimIndices` (39) - `Mod_LoadFaces` (11F560) -
`Mod_LoadVertNormals` (30) - `Mod_LoadVertNormalIndices` (31) - `Mod_LoadLeafs` (120000) - `Mod_LoadMarksurfaces` (120BA0) -
`Mod_LoadNodes` (120E30) - `Mod_LoadLeafWaterData` (36) - `Mod_LoadCubemapSamples` (11F0B0) - `OverlayMgr()->LoadOverlays` -
`Mod_LoadLeafMinDistToWater` (46) - clip portal verts, area portals, areas (41, 21, 20) - `Mod_LoadWorldlights` (15, or 54 with HDR) -
`Mod_LoadGameLumpDict` (11FE40) - `Mod_LoadSubmodels` (1216D0) - `SetupSubModels` (123480) -
**`RecomputeSurfaceFlags`** (vtable slot 0x98 of the loader; loads every material the map uses, hooked by `loadscreen.h`) -
`Map_VisClear` - `Map_SetRenderInfoAllocated`. Between groups it calls the engine VGui object's slot 0xD0 with 3 (a progress
number the bar ignores).

### The lump read (engine 118740, read)

Every `Mod_Load*` above reads its lump with one function, `GetLump(LumpResult* out, int lump)`:

1. Fills `out` from the BSP header the engine parsed (table at 7E5CA8, 16 bytes per lump: offset, length, version, fourCC; the fourCC is the
   unpacked size of an LZMA lump). A lump stored in a separate file (table at 7E63E0, 0x20 bytes per lump) is handled the same way from there.
2. Reads the bytes with the file system (`g_pFileSystem` vtable slots 0x2A0 optimal read size, 0x2A8 aligned allocation, 0x230 read), synchronously, on the game thread.
3. If the data starts with `LZMA` (1802B9F60), allocates the unpacked size with the engine allocator (1EA1F0), unpacks (1802B9F80) and puts the new buffer in `out+0x20` and `out+0x18`.
4. The caller reads `out+0x18` for `out+0` bytes, then frees `out+0x20` with the engine free (1EA210) if it is not null, and `out+0x10` with the file system if it is not null.

So the whole lump read (disk and LZMA) is one replaceable unit: handing back a buffer from the engine allocator in `out+0x18` and `out+0x20`,
with `out+0x10` null, is the same shape step 3 produces.

### `PrecacheLighting` (engine 224CA0, read)

Per static prop (`0x100` bytes each, array at manager+0x38, count at +0x48):
1. A first loop (before the log "PrecacheLighting - start"): per prop, a call through the object at 180611D08 (vtable slot 0 with the prop's model
   data, or slot 2 with its leaf list), which registers the prop's leaves. The whole function is wrapped in an enter/leave pair (the memory allocator object's slots 0x2B8 and 0x2C0, when a convar at 1807E2A28 is not zero).
2. The loop after "start", counting down from the last prop: `DAT_180DBD258` slot 0xD0 (lock) and 0xD8 (unlock) around each prop; per prop whose lighting
   handle (+0x3A in its record) is still -1, the lighting origin is computed by 1E15D0 from the prop's bounds (pure arithmetic) and passed to
   `FUN_180103500` through the object at 1804D8078 slot 3. That function creates a model instance (0x148-byte record in the instance list, so
   `CModelRender::CreateInstance`), then calls its own slots 0x28 (set up the lighting for the cache entry) and 0x70, and `FUN_180110540`.
3. "end", then the flag at manager+0x99 is set.

The measured 5.8 s sits in step 2 (the log shows "PrecacheLighting - start" as the longest step; the next log line is "end"). The work per prop
reaches `AddStaticLighting` (1DEA00, already rewritten by `lightcache.h`) through the lighting slot 0x28. The cache entries are shared and the instance
list is appended to, so the loop is not safe to run on several threads as it stands; see 2.4.

### Materials after Lua (known)

`UncacheAllMaterials` unloads every material, `CacheUsedMaterials` (18CC0) calls `Precache` (CMaterial vtable ADF68 slot 63) on each one in use again: 2.2 s, and the
same material warnings appear a second time. The client's function that asks for it ("client 7DE10" in the earlier notes) was not found at that address in this
pass: client.dll `0x18007DE10` is an 18-byte function that ends in a tail call. Nothing below needs client.dll code; the gate sits on the two material system slots.

## 2. The design

### 2.1 Graph on the core scheduler (`engine/load.h`, `load::Graph`, written and tested)

Nodes with dependencies, each `Worker` (a job on the core's workers at a priority, `G64_LOAD` by default) or `Game` (run by the game thread's `Pump`).
`Start` submits the nodes without dependencies; a node's completion releases its dependants (a counter per node), so there is no polling and no thread of our own.
- **Lua rule.** Everything that touches a Lua state is a `Game` node, run only by `Pump` on the game thread, so one thread is ever in Lua. Workers never get a Lua node by construction (test: Game nodes ran on the game thread only, Worker nodes never).
- **Cancel.** `Cancel` (any thread) makes every node that has not begun skip its body; skipped nodes still release their dependants, so the graph drains and `Done()` turns true. A disconnect mid-load calls it from `OnEnd(false)`, then `Drain` waits for the running jobs. A node that is running finishes.
- **Progress.** Each node has a weight; a node adds its weight once when its body has run to the end. The value only rises, is exactly 1 when everything ran, and does not jump on a cancel.
- Graph and cache are one object per load, built when the map name is known (`loadscreen::g_onMap`).

### 2.2 BSP lump prefetch (`LumpCache`, `engine_load`, written and tested; the one engine patch)

When the map is known and is a loose file in `garrysmod\maps`, a graph runs: one `bsp header` node, then one `bsp lump` node per lump in `PrefetchOrder` (the order of 1). A lump node
reads its bytes at the lump's offset (a handle per job, `FILE_FLAG_SEQUENTIAL_SCAN`), unpacks it with the SDK's `LzmaDecode` when the header says it is packed (Valve's 17 byte header: `LZMA`, size, packed size, 5
property bytes), and keeps it. A lump over 256 MB, or one that would take the cache past 512 MB, is skipped.

The engine's `GetLump` (prologue patched with a 5 byte jump to a stub; the displaced `push rbx; push rsi; push r14` are three whole instructions) asks `LumpCache::Serve` first. It answers only when:
the lump is `Ready`; the engine's own table entry for it (offset, length, version, fourCC) is identical to what the prefetch read from the file; the lump has no override file; it runs on the game thread. Then it copies the bytes into an engine-allocator
buffer, fills `out` in the shape of step 3 above, and frees the cache's copy (each lump is single use, so the footprint is at most what has not been asked for yet). In every other case the engine's own function runs, so a miss costs nothing but the wasted read.
The summary line `engine load: ... N lumps read ahead, M served ...` in `gthruster64-dll.log` shows which of the prefetched lumps the engine used; the ones not served are the next to take out of `PrefetchOrder`.

Not covered: a map packed in an addon (the file is not under `maps\`), collision data read by `CM_LoadMap` with its own file system calls (the 0.9 s `LoadDispInfo` step) unless it comes through the same function, and the lumps in the late step `Mod_LoadGameLumpDict`.
`readahead.h` and `packcache.h` keep warming and unpacking the rest, as today.

### 2.3 One material pass (designed, not coded)

Skipping `UncacheAllMaterials` makes `CacheUsedMaterials` a cheap pass (a precached material returns at once in `Precache`). It is safe only if nothing that changes what a material file resolves to happened between the two calls, that is, if no content was mounted by the server and its scripts. The gate:
take a signature of the file system's search path list (`IFileSystem::GetSearchPath` for `GAME` with pack files) when `Map_LoadModel` starts and again when `UncacheAllMaterials` is called. Same signature: skip the uncache, let the cache pass run. Different: run both as today. An unreadable signature always means "run both".
Why it was not coded: the slot of `GetSearchPath` in `filesystem_stdio` was not read in this pass, and a gate that cannot produce a signature is dead code. The two slots it would swap are the ones `loadscreen.h` already swaps (`HookUncache`, `HookCacheUsed`), so it chains on top of them.

### 2.4 Lighting precache in jobs (designed, not coded)

The loop in 1 cannot be handed to workers as it is: each iteration appends to the model instance list and may create a light cache entry (shared, keyed by grid cell). The split that keeps the engine's results identical:
1. Workers compute per static prop, in parallel, what is pure: the lighting origin (`1E15D0`) and the grid cell and visibility row the entry will use (the same reads `lightcache.h` does). Output: an array indexed like the props.
2. The game thread keeps the loop, in the same order, but the per-prop call finds its inputs ready (the visibility rows decompressed, cells deduplicated) and creates entries without the first-touch cost.
3. With `lightcache.h` already skipping lights an entry cannot see, what remains of the 5.8 s must be measured before more is built: run the vprof capture (`docs/loading-pipeline.md`, the profile in `loadprof.h`) over the step to see how much is entry creation, vertex lighting (`FUN_180110540`) and the instance list, then decide whether step 1 is worth it. This was not measured in this pass.

### 2.5 Lua startup overlap, load screen, progress (designed)

- **Lua** (8 s on a big server) stays on the game thread as `Game` nodes (one per script file, in the engine's order) so the game thread is free between files: `Pump` runs between them and the window update runs. Asset I/O (lumps, model and texture reads through B1/B2/A2) runs on workers at the same time.
- **Load screen as normal frames.** Between two `Game` nodes the loop draws the loading screen; this replaces `loadscreen.h`'s tick hooks, which are deleted when the takeover is on by default.
- **Progress bar** counts finished weight (`Graph::Progress`). `loadbar.h`'s time plan goes away with it.

### 2.6 What B3 needs from B1, B2 and A2

- **Datacache (B2)**: `Prefetch(modelName)` that starts the `.mdl/.vvd/.vtx/.phy` reads and parses on workers and is a no-op for a loaded model; `IsReady(modelName)`.
- **Renderer/streaming (A2)**: `PrefetchTexture(path, mipLevel)` and `PrefetchMaterial(path)` returning at once (a job id); a way to read a job's completion for the graph (a `G64Counter`).
- Until these exist the lump prefetch is the only prefetch; the model, material and texture nodes of the graph are added when their interfaces are there.

## 3. What is in the tree

| File | What |
|---|---|
| `gthruster64/native/engine/load.h`, `load.cpp` | graph, lump cache, engine layer (`Install`, `OnMap`, `OnEnd`, `Pump`, `Progress`), the LZMA lump unpack, byte checks |
| `gthruster64/native/engine/loadtest.cpp` | offline tests (`obj\loadtest.exe`) |
| `gthruster64/native/core/g64core.h` | copy of the core's header (the same bytes the core's author has), so this builds on its own |
| `gthruster64_dll.cpp` | 28 lines: include, `InstallEngineLoad` chained after `loadscreen::g_onMap/g_onEnd`, removal |
| option `engine_load=0` | experimental, default off until it has been run in game |

Every engine patch checks bytes first (`CheckEngine`: `GetLump`, `Map_LoadModel`, `PrecacheLighting`, both allocator functions) and does nothing, with a log line, on a mismatch.

## 4. Risks

- The lump hook returns data that did not come through the engine's own read: the guards above (table equality, no override, single use) are the whole argument for it being the same bytes; it has not been run in game. The first run should compare a map's `Mod_LoadFaces` results with the switch off and on.
- `GetLump` is patched while no load runs (installed at startup, from the module's own thread): if a load was running at that moment the 5 byte write races with the call. The install path in `gthruster64_dll.cpp` runs when the engine is first up, before any map.
- Memory: up to 512 MB of lumps held during a load on top of what the engine allocates. Each lump is released when served, and all are released at the end.
- The core DLL is needed (`gthruster64_core.dll` next to the module). Without it, `engine_load` logs and stays off.
- The `PrefetchOrder` list includes lumps read by functions not decompiled in this pass (`Mod_LoadFaces` and the others behind a call); lump numbers there are the BSP format's, not read from the code. Unused ones are only wasted reads, shown in the summary.
- Material reconcile and the lighting split are designed, not built.
