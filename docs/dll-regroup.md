# DLL layout: what is regrouped and what is left

The approved layout:

- **Ours:** `gthruster64_core.dll` (log, jobs, profiler), `g64render.dll` (the one D3D12 renderer), `g64shaders.dll`,
  `g64stream.dll` (async streaming shared by the file system, the data cache and the renderer).
- **Replaced by thin fronts with the stock names:** `filesystem_stdio`, `datacache`, `materialsystem`, `shaderapidx9`,
  `studiorender`, `stdshader_dx9`.
- **Kept and patched:** `engine`, `client`, `server`, `lua_shared`. Physics is parked (`g64physics-design.md`).

## Done in the integration of 18 December

`gamesdk/` holds the code every replacement DLL shared as copies before:

| File | What | Was |
|---|---|---|
| `convar.h/.cpp` | x64 `ConCommandBase`/`ConCommand`/`ConVar` with the engine's layout and the engine's number formatting | `matsys/convar.*`, copied into the fs, dc and sr branches |
| `console_interface.h` | the x64 `ICvar` (FindVar 12/13, FindCommand 14/15, checked in vstdlib.dll's CCvar vtable) | `matsys/gmod/icvar.h` (renamed: inside `gamesdk/` the name `icvar.h` hid the SDK header of the same name) |
| `game_memory.h/.cpp`, `game_heap.cpp` | allocation through tier0's `g_pMemAlloc`; the C and C++ allocation of a DLL routed to it | `fs/` and `matsys/` copies, identical but for the namespace |
| `sdk_support.cpp` | what the SDK's tier1 sources expect from the tier libraries | `fs/` and `matsys/` copies |
| `tier0.def`, `vstdlib.def` | import libraries for the SDK code | `fs/` and `matsys/` copies |

`build-gamesdk.cmd` builds the SDK's KeyValues and tier1 helpers, the allocation and the import libraries once into
`obj\gamesdk`; `build-fs.cmd` and `build-matsystem.cmd` call it and link `%GAMESDK_OBJECTS%`. The namespace is `g64sdk`;
the material system pulls it into `g64ms` with one using-directive (`console.h`, `material_system.h`).

The VPK reader of the textures and the material tests moved to the generalised pack interface of the file system
(`g64fs::Pack`, `PackSource`, `readEntry` in `fs/pack.h`), so a texture can come out of a GMA or a map's zip too.

## Left to do, in order

1. **`g64render.dll`.** Today the sa12 shader API is compiled three times: into `gthruster64-ingame.dll` (the
   `shaderapi_d3d12` intercept), into the drop-in `shaderapidx9.dll` and into our `materialsystem.dll`. Only one copy
   ever makes a device: our material system does not load `shaderapidx9.dll`, and the intercept stands aside when the
   mapped `shaderapidx9.dll` is the drop-in (`sa12::IsDropIn`). Move `sa12/shaderapi12.cpp`, the material system's
   render backend (`matsys/render_backend.*`, queue, contexts, lightmaps, textures from `render/textures/`) and the
   studiorender drawer behind one exported C interface in `g64render.dll`. `materialsystem.dll`, `shaderapidx9.dll`
   and `studiorender.dll` then keep only their vtables (the slot layouts GMod's closed binaries call) and forward.
   The in-module intercept goes away when `mod_shaderapi` becomes the default.
2. **`g64stream.dll`** (done: `docs/g64stream.md`; the file system serves `AsyncRead*` from it, the data cache submits to it directly; the renderer and `engine/prefetch.*` are still to move). Before: the file system's async reads (`fs/async.*`, one completion port), the data cache's load jobs
   and the texture streaming each run their own pipeline on the core's scheduler. Move the async request queue and
   its completion thread into `g64stream.dll` with priorities per client (model, texture, map lump), so
   `filesystem_stdio.dll` serves `AsyncRead*` from it and the data cache and the renderer submit to it directly
   instead of through `IFileSystem`. The engine-load prefetcher (`engine/prefetch.*`) becomes a client too.
3. **`stdshader_dx9.dll` front** over `g64shaders.dll`: the shader DLL interface with the stock shader names whose
   ported programs come from the pack; the fallback list in `g64shaders.md` stays on the stock shaders until ported.
   The renderer must honour `PassState::gammaTarget` (DecalModulate) first: sa12 does not take `PreparedPass` yet, and the place is the colour view choice in `Renderer::Draw` (`srgbWrite` 0 for a gamma target; see `g64shaders.md` round 6, item 9).
4. **Studiorender in the renderer.** Once (1) exists, the drawer records into the renderer's command stream directly
   instead of the A2 sub-stream API (`sr/a2_api.h`); the eye glint (`SubStream::setGlint`) needs that ordered
   command path (`studiorender-rewrite.md`).

5. **One core.** `materialsystem.dll` and the texture test compile `core/g64core.cpp` into themselves (the material
   system even exports `G64CoreGet`), so in the game it would run a second job scheduler beside `gthruster64_core.dll`.
   Load the core by full path as the drop-in `shaderapidx9.dll` does (`sa12/shaderapidx9_dll.cpp`, `ConnectCore`).

Each step keeps the stock names and slot layouts where a closed GMod binary calls us, ships behind its `mod_*`
switch, and exports no `G64TestedBuilds` until the in-game tests of that module have passed.
