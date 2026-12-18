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
the lump is `Ready`; the engine's whole BSP header (`dheader_t` at engine 7E5CA0, which it reads from the file it opened at 11B276; the lump table at +8 is 7E5CA8; `mapRevision` at 7E60A8)
is byte for byte the header the prefetch read, so a map of the same name that the search paths resolve elsewhere (a download, an addon) is never answered from `garrysmod\maps`; the lump has no
override file; it runs on the game thread. A lump whose table says plain (fourCC 0) but whose data starts with `LZMA` is not kept: the engine decides by the data's magic (2B9F60) and would unpack it.
Packed and unpacked lengths are both capped (they come from the file); an allocation failure in a read-ahead job skips the lump. Then it copies the bytes into an engine-allocator
buffer, fills `out` in the shape of step 3 above, and frees the cache's copy (each lump is single use, so the footprint is at most what has not been asked for yet). In every other case the engine's own function runs, so a miss costs nothing but the wasted read.
The summary line `engine load: ... N lumps read ahead, M served ...` in `gthruster64-dll.log` shows which of the prefetched lumps the engine used; the ones not served are the next to take out of `PrefetchOrder`.

Not covered: a map packed in an addon (the file is not under `maps\`), collision data read by `CM_LoadMap` with its own file system calls (the 0.9 s `LoadDispInfo` step) unless it comes through the same function, and the lumps in the late step `Mod_LoadGameLumpDict`.
`readahead.h` and `packcache.h` keep warming and unpacking the rest, as today.

### 2.3 One material pass (round 2, built)

`UncacheAllMaterials` is skipped when the file system's search paths are the ones the map load started with. `SearchPathSignature` (`load.h`) hashes the output of
`IFileSystem::GetSearchPath("GAME", true, ...)` (VFileSystem022 slot 13; the stock output is documented in `docs/fs-rewrite.md`: lower case, a trailing backslash on loose paths,
a VPK without `_dir`, the length plus one returned) in the order the file system searches. It is read in `OnMap`, when the map becomes known (before `Map_LoadModel`), and again
from `HookUncache` (`loadscreen.h`, through `g_skipUncache`). Same value: the unload is skipped and `CacheUsedMaterials` becomes the cheap pass. A path added, removed or
moved, or a list that cannot be read, gives the old behaviour (unload and reload everything). The file system object comes from `filesystem_stdio.dll`'s `CreateInterface("VFileSystem022")`.
Per-material reload ("only what changed") is not built: the material system does not expose which file a material resolved to, so the decision is all or nothing.
Why it is safe: a material resolves through the search paths only; with the same paths no file a loaded material came from is a different file, and a file that arrived inside an existing
search path (a download) arrives before `Map_LoadModel` in signon 2. The log line `engine load: search paths unchanged ...` shows which way each load went.

### 2.4 Lighting precache in jobs (round 2, built; gain not measured)

What was checked in engine.dll (RVAs): `1E1490` is the per-entry function (arguments: cache entry, origin, leaf, static prop flag). It decompresses the leaf's visibility row through `189850`, which
fills one static 0x2000 byte buffer (so the engine's own row call cannot run on workers), runs `1E4D40` (the ambient part) and then `AddStaticLighting` (`1DEA00`, `lightcache.h`). The lighting origin
function `1E15D0` is not pure arithmetic: it decompresses a row through the same static buffer and calls `LightIntensityAndDirectionInBox`, so it is not run on workers.
What is pure is the choice of which lights an entry visits: it depends only on the visibility row's bytes and the light array. That is what is prepared:
1. Nodes `static props` (reads the `sprp` game lump from the file) and `lighting plan` (the map's own planes, nodes, leaves, models, visibility and world light lumps, kept in `LumpCache` after the engine is served them
   through `Begin(..., pinMask)` / `Pinned`): walks the BSP for each prop's origin leaf and the leaves the lump lists for it, and collects the clusters.
2. Four `lighting rows` nodes decompress the rows of those clusters (`lightprep::BspView::Row`) and select each row's light list with `lightcache::SelectLights`, the function the entry's own walk now uses.
3. A `lighting lists published` Game node (run by `Pump`, called from the load screen's tick) builds the lookup keyed by the row's bytes and sets `lightcache::g_prepared`.
4. `lightcache::Walk` asks `g_prepared` with the row it was given; a hit visits the prepared list, a miss selects as before. A list is used only when the engine's light array has the same cluster, style
   and type per light as the lump (checked once), so a hit is what the entry would have selected itself. Memory is capped at 96 MB of lists.
The saving is the cluster loop and bitmap per entry, not the lights' own math: it may be small. The summary line says what happened:
`engine load: lighting: N entries walked their lights in X ms, H of them from L prepared lists (MB), M rows were not prepared`, and the load's steps over 200 ms are listed as `engine load: step ... ms: ...`, so the first
in-game run shows how much of the 5.8 s is inside the entries' light walk (X) and how much is elsewhere (model instance creation, `1E4D40`, vertex lighting). Whatever X leaves is the next target.

### 2.5 Lua startup overlap, load screen, progress (round 2: progress built; frames and Lua not)

- **Progress bar (built).** `load::Journey` is a `Graph` of `Where::Signal` nodes (a node with no function that finishes when the engine's step is reported): one node per step of the map's last complete load,
  weighted by the time the step took, in a chain, plus one for the tail. `loadbar.h`'s `Bar` hands it the plan (`onPlan`) and each step it reaches (`onStep`) and, when `progress` is set, takes its value from `Journey::Progress`
  (finished weight over total, plus a creep inside the running step that approaches 90% of the step's weight and never passes it). The value only rises, also across a new plan, and ends at 1 (offline test: 200 random loads). The old
  time plan stays: it records the steps, saves the lists and is the bar when `engine_load` is off.
- **Load screen as normal frames (not built).** The engine's load steps are single functions (`Map_LoadModel`, the Lua file runs, the material pass) with no point where our loop could draw a frame between them without
  owning them. What exists: `loadscreen.h`'s tick runs `load::Pump` (the graph's Game nodes) every 200 ms. Owning the steps needs the engine's loops replaced, which this round does not do.
- **Lua** stays as designed: Game nodes per script file when the loop is ours.

### 2.6 What B3 needs from B1, B2 and A2

- **Datacache (B2)**: `Prefetch(modelName)` that starts the `.mdl/.vvd/.vtx/.phy` reads and parses on workers and is a no-op for a loaded model; `IsReady(modelName)`.
- **Renderer/streaming (A2)**: `PrefetchTexture(path, mipLevel)` and `PrefetchMaterial(path)` returning at once (a job id); a way to read a job's completion for the graph (a `G64Counter`).
- **Built in round 2 (`prefetch.h`, `prefetch.cpp`):** the names come from the lumps (the static props' model dictionary, the texture data string table lumps 43 and 44, and the textures named inside a material file once it has been read);
  each file is read through `AsyncReadMultiple` (VFileSystem022 slot 37, `FileAsyncRequest_t` 72 bytes, our own allocator and callback, no control handle) a window of 24 reads at a time, the bytes dropped, so the OS cache is warm.
  The prefetcher issues the next read from a job when one completes; it never blocks a worker and runs no game thread code. A model asks for `.mdl`, `.vvd`, `.dx90.vtx` and `.phy`. A map's reads are capped at 1.5 GB.
  `B2PrefetchModel`, `A2PrefetchMaterial` and `A2PrefetchTexture` are asked first for each name; they answer false until a module fills `prefetch::g_datacache` or `prefetch::g_renderer`, and a name they take is not read.
  The summary line `engine load: prefetch: N files asked for (M not there), X MB read, T textures found in materials, K names taken by the datacache or renderer` is the first check.

## 3. What is in the tree

| File | What |
|---|---|
| `gthruster64/native/engine/load.h`, `load.cpp` | graph, lump cache, engine layer (`Install`, `OnMap`, `OnEnd`, `Pump`, `Progress`), the LZMA lump unpack, byte checks |
| `gthruster64/native/engine/loadtest.cpp` | offline tests (`obj\loadtest.exe`) |
| `gthruster64/native/core/g64core.h` | copy of the core's header (the same bytes the core's author has), so this builds on its own |
| `gthruster64/native/engine/lightprep.h` | BSP tree and visibility reading, static prop parsing, prepared light lists |
| `gthruster64/native/engine/prefetch.h`, `prefetch.cpp` | names from lumps, material text parsing, the windowed prefetcher, the A2 and B2 hooks |
| `lightcache.h` | `SelectLights`, `ListLights`, `BuildIndex`, `g_prepared`, entry timing |
| `loadbar.h`, `loadscreen.h` | `onPlan`/`onStep`/`progress` on the bar; `g_skipUncache`, `g_onStepDone`, `g_onTick` |
| `gthruster64_dll.cpp` | `InstallEngineLoad` chained after `loadscreen::g_onMap/g_onEnd`, sets the hooks above, removal |
| option `engine_load=0` | experimental, default off until it has been run in game |

Every engine patch checks bytes first (`CheckEngine`: `GetLump`, `Map_LoadModel`, `PrecacheLighting`, both allocator functions) and does nothing, with a log line, on a mismatch.

## 4. Risks

- The lump hook returns data that did not come through the engine's own read: the guards above (table equality, no override, single use) are the whole argument for it being the same bytes; it has not been run in game. The first run should compare a map's `Mod_LoadFaces` results with the switch off and on.
- `GetLump` is patched while no load runs (installed at startup, from the module's own thread). `Install` refuses while the engine's loading flag (7E22B4) is up, so a `+map` start
  that is already loading keeps the stock read for that session instead of racing the 5 byte write.
- Checks: `GetLump` (118740, 23Bh bytes) and the lump helper's destructor that frees what it hands out (118B90, 3Ch bytes: `+20h` with the engine free 1EA210, `+10h` with the file system's slot 2B0h)
  are proved by hashes of all their bytes; `Map_LoadModel`, `PrecacheLighting` and the two allocator thunks by their prologues.
- `Remove` from another thread (the hand-over to a newer instance) only restores the 5 bytes and leaves the load's state alone, since the game thread may be inside it; on the game thread it ends the load first.
- Memory: up to 512 MB of lumps held during a load on top of what the engine allocates. Each lump is released when served, and all are released at the end of the load, the
  pinned lumps and the prepared light lists included (they were kept until the next map before; nothing asks for them once `g_prepared` is cleared).
- The core DLL is needed (`gthruster64_core.dll` next to the module). Without it, `engine_load` logs and stays off.
- The `PrefetchOrder` list includes lumps read by functions not decompiled in this pass (`Mod_LoadFaces` and the others behind a call); lump numbers there are the BSP format's, not read from the code. Unused ones are only wasted reads, shown in the summary.
- The material pass trusts that the search path list is the whole input of a material's file; a server that changes content without changing the list (rewriting a file inside an existing path after the map is known) would keep the old material until the next load.
- The prefetch reads real files with the engine's file system: the first run must show the engine's own load not getting slower (disk contention); the window (24) and the byte cap are the knobs.
- The `FileAsyncRequest_t` layout and slot 37 are those of the SDK and of `docs/fs-rewrite.md`; a read the file system refuses before queueing is assumed to give no callback.
- Prepared light lists assume the engine's light array equals the lump's in cluster, style and type; if it does not (`...the engine's lights differ from the lump's`) nothing is used and nothing is lost.
- The bar value comes from step weights of the last complete load of the map; the first load of a map uses the rough plan as before.
