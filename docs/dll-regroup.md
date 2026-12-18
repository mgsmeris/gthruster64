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

## Done: `g64render.dll` (items 1 and 5)

`g64render.dll` holds sa12 (`sa12/shaderapi12.cpp`), the texture library, the material system and its render backend
(`matsys/`), the file system readers it uses (`fs/`), and `gamesdk/`. It is built once by `build-render.cmd`
(`obj\g64render.dll`, `obj\g64render.lib`). Its exports (`render/g64render.def`):

- `G64RenderCreateInterface(name, returnCode)`: the factory of everything the material system serves (the
  `VMaterialSystem` interfaces, the shader API and the shader device);
- `G64RenderSetCvarSlot(void**)`: where the material system publishes its `ICvar` for the front's `cvar` data export;
- the `Sa12*` C functions: the device, texture import and retargeting, the switches and warm-up settings, the log and
  profiler sinks, and the statistics the tests and the telemetry read.

The fronts export only what the stock DLL exports. `materialsystem.dll` (`matsys/front_main.cpp`) exports
`CreateInterface` and the data export `cvar`; the drop-in `shaderapidx9.dll` (`sa12/shaderapidx9_dll.cpp`) exports
`CreateInterface`. Both load `g64render.dll` through the delay-load hook in `render/render_link.cpp` (candidate folders:
their own, `bin\win64\`, the parent) and call `LoadRenderDll()` in their factory, never in `DllMain`.
`gthruster64-ingame.dll` links the same import library with delay load; its `shaderapi_d3d12` intercept prepares sa12
(`PrepareRenderer`: log, profiler, switches, warm-up) lazily in the first factory request through `sa12::g_prepare`.

Deviation from the first plan: the Valve objects and vtables live in `g64render.dll`, not in the fronts. The fronts only
forward the factory call; a front has no copy of sa12, the material system or the core, and the closed binaries still see
the stock names and slot layouts, because the objects they receive are the same ones. Keeping the vtables in the front
would have meant a second export surface for every slot with no gain.

One core: `render/core_link.cpp` resolves `gthruster64_core.dll` (already loaded, else beside the module, in `..\`, in
`..\..\`). `materialsystem.dll` no longer exports `G64CoreGet` and carries no scheduler of its own; the offline tests that
compile matsys sources still link `core/g64core.cpp` themselves.

Removed as duplication: the sa12 compile in `gthruster64-ingame.dll` (`build.cmd`), the separate sa12 compile of the
drop-in `shaderapidx9.dll` and of `materialsystem.dll`, the core compile in the material system, and the `dll_main.cpp` of
the material system (now `render/render_main.cpp`).

The redirect loader (`redirect.h`) knows what each replacement needs: `materialsystem` and `studiorender` need
`g64render.dll` and `g64stream.dll` beside our folder, `shaderapidx9` needs `g64render.dll`, `filesystem_stdio` needs
`g64stream.dll`, `datacache` needs our `filesystem_stdio` and `g64stream.dll`. A missing dependency refuses that
replacement and everything that needs it, with the reason in the log. The launcher installs and verifies
`gthruster64_core.dll`, `bin\win64\g64stream.dll` and `bin\win64\g64render.dll` like the module; a damaged or missing
shared DLL that cannot be repaired starts the game without gThruster64.

Also done: `PassState::gammaTarget` (`sa12/pass_state.h`: `ApplyPassState` writes a g64shaders pass into snapshot fields,
`srgbWrite` 0 for a gamma target, which `Renderer::Draw` already turns into the target's linear view; `sa12test`
checks it). `PassState` lives in `shaders/pass_state.h` and `Snapshot` in `sa12/snapshot.h`, so sa12 (C++17) reads them
without `g64shaders.h` (C++20).

## Left to do, in order

1. **The in-module intercept** goes away when `mod_shaderapi` becomes the default.
2. **`g64stream.dll`** (done: `docs/g64stream.md`; the file system serves `AsyncRead*` from it, the data cache submits to it directly; the renderer and `engine/prefetch.*` are still to move).
3. **`stdshader_dx9.dll` front** over `g64shaders.dll`: the shader DLL interface with the stock shader names whose
   ported programs come from the pack; the fallback list in `g64shaders.md` stays on the stock shaders until ported.
   Nothing in sa12 consumes `PreparedPass` yet: the draw that takes a pass builds its snapshot with `ApplyPassState`,
   binds the program, constants and textures of the pass, and is the next piece.
4. **Studiorender in the renderer** (the services are written and tested offline; the model files and the in-game run are open).
   - `matsys/studio_services.*` is the renderer's part of the A2 services, served as `G64StudioServices001`
     (`sr/a2_connect.h`) by the queued modes of the material system (not in the immediate mode, which has no render
     queue). A draw is one slot of the recorded frame buffer: `reserveOrdered` appends a command that waits for the slot,
     `prepareBind` runs the proxies and snapshots the variables on the game thread
     (`QueuedRenderContext::prepareBind`), a worker records the draw into the slot with `StreamRecording`
     (`sr/stream_record.h`), and the render thread replays it through `sr::ContextStream` (`sr/context_stream.*`), which
     issues the calls the stock studiorender makes on the render context, with the variables of the draw (colour
     modulation, eye constants, `$glint`) overridden in copies. Geometry is created on the render thread
     (`RenderQueue::post`) from the blob, with the exact-format flag so the vertex size is the packer's, and drawn
     with a base vertex (`Sa12SetMeshBaseVertex`). `ComputePixelWidthOfSphere` and `ComputePixelDiameterOfSphere` are
     implemented from the transform shadow (`matsys/pixel_size.h`, stock `0x180035190`: the width is twice the diameter).
   - The eye glint render target is `ContextStream::drawGlintTarget`: `PushRenderTargetAndViewport`, clear colour,
     `___glintbuildmaterial` (shader `EyeGlint`) under identity model, view and projection matrices, restore.
   - `sr/stock_services.*` is the stock-interface path over any material system: `StockFront` carries every draw out at
     the call on the game thread (`recordsAsynchronously()` is false, so the drawer records inline), and the material,
     texture, decal and debug-draw services are the stock interfaces. `sr_main.cpp` connects the material system's own
     services when `QueryInterface("G64StudioServices001")` answers and the stock-interface path when it does not.
   - `matsys/studiotest.cpp` (run by `build-matsystem.cmd test`, modes 1 and 2): the same scenes through both fronts give
     equal images byte for byte, including a model range reached through a base vertex, colour modulation, a slot filled
     from a worker thread, and the glint render target.
   - Open: `sr_main.cpp`'s connect still returns false because there is no `ModelFileSource` (the model files from the
     data cache, B2). Not done in the renderer: colour streams (static prop vertex lighting) and GPU flex accumulation
     (`morphWeights`), which the renderer's host leaves out (a prop is lit by its ambient cube, a model is drawn
     unflexed); the procedural glint image upload from the render thread (the texture library is game-thread only, so the
     renderer's host logs it once and the render target glint, the path used at DX level 90 and up, is the one that works);
     the previous material is not rebound after a glint draw (the next bind sets it). The conditions of
     `MaterialInfo::usesEnvCubemap`, `usesFrameBuffer` and `usesBumpmap` in the stock-interface path are
     `UsesEnvCubemap()`, `NeedsFullFrameBufferTexture(false)` and a defined `$bumpmap` or `$phong`, not checked against `0x180063100`.

Each step keeps the stock names and slot layouts where a closed GMod binary calls us, ships behind its `mod_*`
switch, and exports no `G64TestedBuilds` until the in-game tests of that module have passed.
