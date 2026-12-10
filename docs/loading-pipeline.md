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
