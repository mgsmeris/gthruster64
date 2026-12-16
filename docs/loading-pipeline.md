# Asset loading in GMod x64: what runs where

> **Correction (10 Dec 2026).** The model section below is partly wrong. `sub_13180` is
> only bookkeeping for pending loads. The real work is `10DC0` (process one pending load)
> into `10130` (build into the cache), then `B5E0` (hardware data) or `B280` (vertex
> data). The cache does have a per-frame pass: vtable function `F8D0` jumps to `10FA0`,
> which walks every pending load and stops at the first one still reading. See
> `docs/scouting-notes.md` for measurements.


Findings from the shipped binaries (bin/win64, December 2026 build). RVAs are for that
build only; the module must verify bytes before patching.

## Models (datacache.dll, CMDLCache)

| RVA | What it is | Notes |
|---|---|---|
| sub_D130 | `CMDLCache::GetAsyncLoad(type)` | reads the three hidden settings |
| sub_133D0 | `CMDLCache::SetAsyncLoad(type, bool)` | returns the old value; part of the public `IMDLCache` interface |
| sub_F1B3 (fragment) | hardware data load (`models/%s.vtx`, `.dx90.vtx`) | checks mesh async |
| sub_F4E3.. (fragment of sub_F480) | vertex data load (`.vvd`) | checks mesh async |
| sub_14F65 | collision load (`.phy`), "Sync"/"Async" | checks vcollide async |
| sub_13180 | processes a finished (or pending) load for a data type | called by the loaders |

Types (public `imdlcache.h`): 0 studiohdr, 1 hardware data, 2 vcollide, 3 anim block,
4 virtual model, 5 vertexes. `SetAsyncLoad` maps 1 and 5 to `mod_load_mesh_async`,
2 to `mod_load_vcollide_async`, 3 to `mod_load_anims_async`.

The settings are registered with the development-only flag (value 2), default "0":
`mod_load_mesh_async` (ConVar at 6E6E0), `mod_load_vcollide_async` (6EC70),
`mod_load_anims_async` (6E7B0). Users cannot set them; `SetAsyncLoad` can.

How a load works (vertex data, the others follow the same shape):
1. Build the file name, fill a file-system async request, call the file system's
   async read (vtable +0x128). Flags: 1 when async is on, 5 (adds the "synchronous"
   flag) when off. So even today's path goes through the async reader, just blocking.
2. Record the pending load in the cache's list.
3. Call sub_13180: with async off it waits and returns the data; with async on it
   returns nothing until the read has finished, and the caller gets no data this frame.

What async mode moves off the game thread: only the file read. What stays on the game
thread when the data arrives: building the vertex/hardware data (studiorender's model
load, vertex and index buffers) and loading every material and texture the model uses.

## Textures and materials (materialsystem.dll, shaderapidx9.dll)

No background loading exists. The only related strings are `mat_queue_mode`,
`mat_picmip`, and a "texture preload" list. A texture is read, processed and handed to
Direct3D the first time something uses it, on the game thread (the Direct3D calls are
forwarded to the material system's thread in queued mode).

Functions found (materialsystem.dll):

| RVA | What it is |
|---|---|
| sub_3FD70 | texture load, whole (called at 3D4A4 from the texture's download path) |
| sub_3ECF0 | reads and processes the `.vtf` / `.hdr.vtf` file (called at 3FF07) |
| sub_10210 | reads a `.vmt` material file, applies patches (called at FAD1 from sub_F850, the material's variable setup) |

Timers for these and for the model data loads (datacache 13180 call sites) are in the
module's site list as `load: ...`; they also show up per hitch frame.

## What we don't know yet

Which part of a load actually takes the time in a hitch frame: file read, mesh
building, material parsing, texture processing or the Direct3D upload. The capture
showed little time waiting on disk, so the read is probably not the main cost, which
would make the built-in async settings a small win on their own. The hitch report in
the module (frames >= 30 ms with their slow stages) answers this; it needs one run in
the game (singleplayer is enough).

## Plan

1. Run the hitch report in singleplayer; time the model load, material load and
   texture load functions with the call timers.
2. Turn on mesh and animation async through `SetAsyncLoad` (never collision) and
   compare.
3. Build our own background path for whatever dominates: most likely reading and
   processing textures on a worker thread, drawing a stand-in until ready, and handing
   the finished data to Direct3D in small pieces per frame.

## A load that never freezes (loadscreen.h, readahead.h)

Switches `loading_responsive` and `loading_readahead`. Tested offline only so far.

### Where the long frame comes from

Joining a public server (15 Dec 2026, 16:58): one frame of 27.8 s, all of it inside the
network message that moves the client to the spawn state (engine B2950, `SetSignonState`).
A second server at 17:04: 22.2 s.

| Step in that frame | 16:58 | 17:04 |
|---|---|---|
| Lua calls | 8.4 s | 7.9 s |
| `SetGamemode` | 2.4 s | 1.7 s |
| `LoadGamemode` | 1.1 s | 2.0 s |
| File reads (`CBaseFileSystem::Read`) | 6.1 s, 38,315 calls | 5.4 s, 20,050 calls |
| Read by the process | 3,689 MB | 2,949 MB |

The rows overlap (scripts are read inside the Lua steps), so they do not add up to the frame.

After client Lua has started, client.dll 7DE10 asks the material system to unload every
material and load every one in use again (F5A80: `UncacheAllMaterials`, then
`CacheUsedMaterials`). console.log agrees: the same material warnings appear twice in every
load, the second time after Lua startup. This is likely most of the non-Lua part of the
frame; the summary line below measures it. Skipping it is not safe as it stands: scripts and
gamemodes can mount content that changes what a material file says.

The precache phase before that frame already repaints: the engine calls its loading repaint
(153FB0, `V_RenderVGuiOnly`) between string table entries, at most every 80 ms (9BFA0).

### Keeping the window alive

Between two items of a step, at most every 200 ms and never for more than about 5% of the
load, the module draws the loading screen and looks at the window's message queue. Points:

| Point | How | Covers |
|---|---|---|
| The engine's load step log (`COM_TimestampedLog`) | import slot 398C30 | BSP lumps, collision, static props, each model, server start |
| Before and after a Lua file | lua_shared vtable 8D8C8 slot 97, `FindAndRunScript` | client and server Lua startup, gamemode, entities |
| Before the next surface of the map | `CMaterial` vtable ADF68 slot 21, only for the call at engine 11E8B2, hooked only during a load | `RecomputeSurfaceFlags`, which loads the map's materials |
| Before the next material | `CMaterial` vtable ADF68 slot 63, only for the call at materialsystem 18D47 | the reload of all materials |

Rules: game thread only, only while the engine's loading flag (7E22B4) is set, never inside a
material system frame, never inside another repaint. The repaint is the engine's own less the
panel `Simulate` (panel logic during Lua startup) and less the video configuration check
(1147A0, which can reload all materials). The client DLL's panels are hidden while the UI
panels paint, as in the engine's repaint.

Windows stops calling a window "not responding" only for a `PeekMessage` without a filter
(measured: filtered calls and `GetQueueStatus` do not count). It is called without removing
anything: keys, clicks and close requests wait for the next normal frame. Messages another
thread sends directly are delivered by any such call; the engine's window procedure (230D50)
only queues events or console text for them.

One item that takes long by itself still blocks: a single Lua file, `UncacheAllMaterials`, one
large BSP lump. The summary names it.

### Reading ahead

While a load runs, the file system's reads are noted as 256 KB blocks per file, in order, and
kept per map in `gthruster64\readahead` when the load completes (the 20 newest lists). The next
load of that map reads the same blocks on two threads of the module and drops the data, which
leaves them in the Windows file cache. The game's reads are not changed or answered, so the
contents are the same by construction. A map without a list gets its loose BSP read ahead.

Offline, 256 MB of the game's packs read in 88-124 ms after being put out of the Windows cache
and in 41-55 ms after read-ahead. That is a fast drive reading large blocks; a load reads many
small files, and the gain there is not known. With everything in the cache already (a second
load soon after) there is no gain.

Not moved: decompression and parsing. VTF and VMT processing runs inside functions that also
create engine objects, so there is no step to hand to a worker with a provably equal result.

### The bar and the moving picture (loadbar.h)

Switch `loading_bar`. Two things are on screen during a load:

| What | Drawn by | Moves when |
|---|---|---|
| The loading page (GMod's own, or the server's from `sv_loadingurl`) | `html_chromium.dll`, on the browser's own threads | The page's panel is painted: it copies the newest picture then (menusystem D260). Any repaint is enough; there is nothing to pump |
| The dialog with status text and bar, bottom right | `GameUI.dll`, `CLoadingDialog` | `CGameUI::UpdateProgressBar` (244D0) is called; the engine then repaints if a segment changed |

The bar's values while joining a server, read from the engine's table (4F6230) and its callers:

| Moment | Value |
|---|---|
| Begin, challenge, connected, server info | 5, 10, 15, 20% (the dialog starts again at 0 after 15%) |
| String tables, all within a moment | 25 to 75%: the next value is looked up by number (18), not by list position |
| Downloads | Share of the files, from 0 again |
| "Loading the map..." | 79%. The eight updates inside the map load are dropped: number 3 is lower than the string tables' 17 |
| Server content; client info sent; signon data | 80%; 89%; 85% |
| Client Lua and the reload of all materials | 90% |
| Connected, ready | 95%, 99% |

loadbar.h replaces the value, not the text: time gone by the steps of the map's last complete load
(`gthruster64\loadbar`, the 40 newest lists), never backwards. The first load ever uses rough
shares that were assumed, not measured.

A bar or percentage inside a server's own page is that page's script. It gets the status texts and
the number of files from GMod's menu Lua, which runs in the panel `Simulate` of a normal frame, so it
does not hear anything during a long step. That cannot be changed natively without running menu Lua
inside a load step.

The `Sleep` in the load profile of 16 Dec is the frame limiter (engine 22C194 and 22C1A7) between
frames, while the client waits for the server. It is not called by the repaint: the profile lists
functions by time, not by caller.

### The summary

After each load gthruster64-dll.log gets: total time, the longest time without a window update
and the step it ended in, repaints by the engine and added, Lua files, models and material
reloads with their times, file reads and MB, and the five longest steps. Goal: the longest time
without a window update is well under 1 s.
