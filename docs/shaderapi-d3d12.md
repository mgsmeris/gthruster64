# Native D3D12 shader API (shaderapidx12)

Source renders everything through one module, the shader API. The material system, studiorender
and the shader DLLs (stdshader_dx9 and GMod's own) call it through a fixed set of interfaces;
none of them call Direct3D. The stock module, `shaderapidx9.dll`, implements those interfaces on
Direct3D 9. This project replaces that module with one that implements the same interfaces
directly on Direct3D 12: no Direct3D 9 device, no D3D9 objects, no D3D9 calls.

The D3D9-on-D3D12 device (`d3d9on12.h`, stages 1–4 in `d3d12-backend.md`) sat under the stock
module and answered D3D9 calls. It is superseded by this design. Its D3D12 core (queue and frame
pacing, upload ring, descriptor heaps, pipeline-state cache, command-stream thread, parallel
command lists) moves under the new shader API; its D3D9 interface layer is not used.

## Where it plugs in (measured)

- The launcher calls `IMaterialSystem::SetShaderAPI("shaderapidx9.dll")`. `CMaterialSystem::CreateShaderAPI`
  loads the module and takes its `CreateInterface` through `Sys_GetFactory`, which calls
  `GetProcAddress` (reference: `materialsystem/cmaterialsystem.cpp`).
- GMod's `materialsystem.dll` imports `GetProcAddress` and `LoadLibraryExA` from KERNEL32 (PE import table).
- `CMaterialSystem::Connect` then asks that factory for `ShaderDeviceMgr001`, `MaterialSystemHardwareConfig012`,
  `ShaderApi030`, `ShaderDevice001` and `ShaderShadow010`. Other modules reach them through the
  material system.

The switch (`sa12/sa12_hook.h`): when shaderapidx9.dll is mapped (loader notification), the
`CreateInterface` entry of its export table is pointed at a stub next to the module that jumps
to our factory. Every `GetProcAddress` for it, materialsystem's included, gets the switch. The
first request decides once for the session: if no adapter makes a D3D12 device, every request
goes to the stock factory and the game runs on shaderapidx9 as before (logged). Names our
factory does not serve also go to the stock factory. The export entry is checked before it is
written and put back by `Disarm`; nothing on disk changes. Option: `shaderapi_d3d12` in
`gthruster-options.txt` (it takes precedence over the older `render_d3d12`).

### The drop-in module (`shaderapidx9.dll`)

The same sources build a second target, `obj\sa12\shaderapidx9.dll` (`sa12/shaderapidx9_dll.cpp`
plus `shaderapi12.cpp`), which `build.cmd` copies to `dist\bin\win64\` and `package.cmd` ships as
`gthruster64\bin\win64\shaderapidx9.dll` (in the manifest, so the installer and the launcher's
repair place and check it like any other file). The redirect loader (`redirect.h`) loads it in
place of the game's file when `mod_shaderapi=1` and its build list allows it. Nothing intercepts
a factory then: materialsystem gets our `CreateInterface` from the file it loaded.

- **Exports.** The stock file exports `CreateInterface` and a data symbol `cvar` (tier1's
  `g_pCVar`); ours exports `CreateInterface` only. No game binary imports `cvar`: the import
  tables of every DLL and exe in `bin\win64\`, `garrysmod\bin\win64\` and the game folder
  (`engine`, `materialsystem`, `studiorender`, `launcher`, `stdshader_dx9`, `client` among them)
  name no `shaderapidx9.dll` at all, delay-loads included. The module is only reached through
  `GetProcAddress(..., "CreateInterface")`.
- **Interfaces served** (the version strings in the stock file; `VShaderUtil001`,
  `VEngineCvar004`, `VFileSystem022` and the others found there are interfaces it asks for):
  `ShaderDeviceMgr001`, `MaterialSystemHardwareConfig012`, `ShaderApi030`, `ShaderDevice001`,
  `ShaderShadow010`, `DebugTextureInfo001` and `VBAllocTracker001`. Every other name returns
  null with `IFACE_FAILED`, as the stock factory does.
- **Core.** On the first `CreateInterface` call (never in `DllMain`; materialsystem calls it after
  `Sys_LoadModule` has returned, outside the loader lock) the DLL loads
  `gthruster64_core.dll` by full path from the gthruster64 folder, two levels above itself, opens
  `gthruster64-dll.log` through it (the first user names the file) and hands the profiler to the
  shader API. It reads the four `shaderapi_*` switches from `gthruster-options.txt` there.
- **Build lock: not exported yet.** The loader refuses a file with no readable
  `G64TestedBuilds` export ("build unknown ... has no readable G64TestedBuilds export"). This
  DLL has not been run in the game, so the export is only a commented-out line in
  `shaderapidx9_dll.cpp`. The commit that has it tested adds the line with the SHA-256 of the
  game's `engine.dll`, `client.dll` and stock `shaderapidx9.dll`.
- **The in-module path stays.** `shaderapi_d3d12` and the factory intercept work as before and
  share the same object file; the intercept goes in the commit that makes `mod_shaderapi` the
  default. The two never both serve: when the `shaderapidx9.dll` that is mapped exports
  `G64TestedBuilds` (only our drop-in does, and the redirect loads no file without it), the
  intercept leaves its export alone and logs that it stands aside (`sa12::IsDropIn`). Two copies
  would each make a D3D12 device and write the same cache files.
- **Shader cache.** Both paths use `<GarrysMod>\gthruster64\shadercache` and
  `gthruster64\gpu-lost.txt`: the drop-in names the gthruster64 folder with `Sa12SetDataFolder`
  before any device is made. The files come from the same `shaderapi12.obj`, so their format is
  the same, and switching between the paths keeps a warm cache.
- **Not moved yet.** The telemetry and profiler hooks the in-game module reads
  (`Sa12FrameStats`, `Sa12LiveState`, `Sa12PresentThread`, `Sa12SetShaderEvents`) are not
  reachable from a separate DLL.
- **Test.** `sa12dlltest` copies the DLL and the core into a folder with the game's layout, loads
  it with `LoadLibrary`, checks the export list and that no build list is exported, asks for
  each interface by name (the header's last slot against GMod's slot count, every vtable entry
  inside the DLL), makes a device and swap chain on a hidden window, checks the shader cache is
  `gthruster64\shadercache`, and reads the log the DLL wrote through the core. The scratch folder
  (`%TEMP%\sa12dlltest`) is emptied at the start of each run.

### dxsupport.cfg and KeyValues

`GetRecommendedConfigurationInfo` fills a `KeyValues` the material system owns. The config file
(`bin\dxsupport.cfg`, 887 groups in the installed copy) is parsed by our own reader; the
selection follows the reference (`CShaderDeviceMgrBase`): DX level group, card group, DX level and
vendor group, then the RAM and video memory groups, then `ConVar.mat_dxlevel`. Values are
written into the game's KeyValues directly. Its layout, observed in materialsystem.dll's
constructor: 0x40 bytes from `KeyValuesSystem()` (vstdlib export) slot 1, key symbol at +0,
string +8, wide string +0x10, value +0x18, type byte +0x20, escapes +0x21, conditionals +0x22
(defaults to 1), peer +0x28, first subkey +0x30, chain +0x38. Key symbols come from
`KeyValuesSystem()->GetSymbolForString` (slot 3).

## Interfaces (measured against GMod's binaries)

Version strings in GMod x64's `shaderapidx9.dll` and `materialsystem.dll` are the reference
ones. Slot counts were read from the vtables in `shaderapidx9.dll` through its RTTI and compared
with the reference headers (`public/shaderapi`, `public/materialsystem`):

| Interface | Version | GMod interface slots | Reference | Difference |
|---|---|---|---|---|
| IShaderDynamicAPI + IShaderAPI | ShaderApi030 | 258 (vtable 289 with the class's own) | 259 | +1 at 99 (sampler border addressing); reference 253-258 absent; 4 GMod-only at 254-257 |
| IShaderDevice | ShaderDevice001 | 33 (vtable 41) | 34 | no GetDisplayDeviceName |
| IAppSystem + IShaderDeviceMgr | ShaderDeviceMgr001 | 15 (vtable 17) | 15 | none |
| IShaderShadow | ShaderShadow010 | 52 (vtable 57) | 52 | none |
| IMaterialSystemHardwareConfig + IHardwareConfigInternal | MaterialSystemHardwareConfig012 | 74 (vtable 78) | 75 | no CanStretchRectFromTextures |
| IDebugTextureInfo | DebugTextureInfo001 | 6 | 6 | none |
| IMesh (IVertexBuffer, IIndexBuffer) | | 27 + 13 | 27 + 13 | none |

The full slot map, with the evidence for each finding, is `gthruster64/native/sa12/gmod-vtables.md`.
The four headers that differ are copied with GMod's layout into `sa12/gmod/` and come first on
the include path; the others are used as they are. The GMod-only slots are named by what they
do (`SetSamplerBorderAddressing`, `OverrideTextureFilter`, `OverrideBlend`, `OverrideBlendAlpha`,
`GetFogMaxDensity`); their real names are not in the binaries. 255 is the colour blend and 256
the alpha blend (decompiled; `sa12/gmod-dynamic.md`). `sa12test` checks 14 slot numbers (read from the
compiler's vcall thunks) against GMod's.

## Parts

1. **Device manager and device.** Adapters and modes through DXGI, the device, a flip-model
   swap chain, present, resize, alt-tab. Hardware config reports what the D3D12 device does;
   the DX level reported stays on Source's scale (9.x: the highest level stdshaders know).
2. **Shadow state.** `IShaderShadow` calls made while a material's snapshot is built become a
   pipeline description (blend, depth, stencil, raster, shaders, vertex format). Each snapshot
   maps to pipeline state objects, created on first use and cached on disk.
3. **Dynamic state.** `IShaderDynamicAPI`: constants, textures, samplers, matrices, lights,
   fog, as root constants and descriptor tables, recorded on the command-stream thread.
4. **Meshes.** Static vertex and index buffers in default heaps; dynamic meshes from a ring
   per frame. The mesh builder writes straight into upload memory.
5. **Textures and render targets.** Created as D3D12 resources, uploaded through the ring,
   with views in the descriptor heaps. Readback for screenshots and `ReadPixels`.
6. **Shaders.** The shader DLLs name shaders and combo indices. GMod's shaders ship as `.vcs`
   files whose combos were compiled for its own shader DLLs. Each combo that is used is turned
   into Shader Model 5 once and cached on disk. Where the reference HLSL source matches GMod's
   shader exactly, it is compiled directly to SM5. Otherwise the bytecode is converted with
   the stage 2 converter, which compiles 100% of the shipped corpus.
7. **Threading.** The calling thread records; the command-stream thread builds the lists;
   emitter threads record them in parallel.

## GMod differences found while building it (measured)

Each has its evidence in `sa12/gmod-vtables.md`, `gmod-vtf.md` or `gmod-dynamic.md`.

- **IMaterial:** GMod adds one slot at 57; a reference slot of 57 or higher is one higher
  (DrawMesh 72, IsVertexLit 19).
- **IVTFTexture:** slots 0-53 are the reference's. There is no GetMipmapRange or UnserializeEx;
  slot 54 is NormalizeTopMipLevel.
- **LightState_t:** same size, but GMod writes static vertex lighting to byte 5, which the
  sdk header calls `m_bStaticLightTexel`.
- **FlashlightState_t:** 0x98 bytes, not 0x88. Orthographic bounds and three flags follow
  `m_nShadowQuality`, so the scissor fields move by 16 bytes. The API keeps and returns
  GMod's bytes.
- **Command buffers:** the reference commands, plus 2004 (point filtering on one sampler:
  mode 1 all filters, 2 magnification only).
- **GMod-only methods:**
  - `OverrideBlend` and `OverrideBlendAlpha` take the colour and alpha blend from the caller
    until released;
  - `OverrideTextureFilter` replaces min, or mag and mip, on every bind;
  - `SetSamplerBorderAddressing` sets border addressing on one sampler, with no border colour.
- **Unchanged:** LightDesc_t (88 bytes), render parameters (20 of each kind), occlusion query
  results.

## Draw path

- **Root signature:**
  - one constant buffer each for vertex, pixel and the converter's fixed values;
  - one single-descriptor table per sampler register.
- **Textures and samplers:**
  - Each texture's views live in the shader-visible heap.
  - Each sampler state has one descriptor, made on first use.
  - So a draw points tables at existing descriptors and copies nothing.
  - A texture's descriptor slots are reused only once the GPU is past the frame that freed them.
  - Formats read as in Direct3D 9 (measured on an RTX 3060, checked by sa12test): L8, A8L8 and 16-bit
    colour are decoded on an sRGB read. DXGI has no sRGB format for them, so I8, IA88, BGR565 and
    BGRA5551 textures are stored as 8888 (render targets are not). Channels V8U8, R32F and ATI2 lack
    read 1, and ATI2's two blocks are swapped against BC5.
  - A sampler without a texture of its type reads opaque black, from a small texture: a null view
    has alpha 0. The log names the material, once per snapshot and 60 at most ("reads samplers
    without a texture").
- **Caches, keyed by 64-bit hashes:**
  - converted shaders by combo and options;
  - input layouts by shader and vertex format;
  - pipelines by snapshot (without the stencil and alpha refs, which are dynamic), shaders,
    layout, topology, cull mode and formats.
- **Redundant work skipped:**
  - Bindings, viewport, scissor, stencil ref and streams are set only when they differ from
    what the list has.
  - Constants: each stage keeps the range of registers written with new values since its last
    buffer (a write of the value a register holds changes nothing). A draw reuses the stage's
    last buffer while none of the registers its shader reads (c0 .. c[constF-1], and the integer
    and bool registers only if it reads them) changed; registers written above that only shrink
    what the buffer is valid for. A new buffer holds c0 .. c[constF-1], with the integer block
    only for shaders that read it. Switch: `shaderapi_constant_reuse` (off: both stages
    uploaded every draw). sa12test compares every draw's buffers with the register file.
  - Targets and texture states are taken again only when the render targets, the bound
    textures, any resource state or the command list changed; each texture keeps its sampler
    descriptor and the state it was made from.
- **Passes without a pixel shader** (WriteZ, DepthWrite without alpha clip, Occlusion,
  WriteStencil: "no pixel shader on Direct3D") ran on D3D9's fixed-function pixel stage with
  colour and alpha writes off; they get a pipeline without a pixel shader (depth and stencil
  only). These were the ~226 skipped draws a frame in game. Switch: `shaderapi_depth_only_draws`.
  Such a pass with colour writes or alpha test on is still skipped, and counted by reason
  in the 10 s log line ("skipped by reason").
- **Cost (sa12test `SA12_BENCH`, without the validation layer):** 10,000 draws of a static mesh
  with two alternating textures take 4.4 ms on the calling thread. Before the rewrite they took
  80.9 ms.

## Texture memory (`shaderapi_texture_heaps`, sa12/heaps.h)

Textures are placed in shared heaps instead of each in memory of its own.

- 64 MB heaps with 64 KB steps, and 16 MB heaps with 4 KB steps for small textures. The smallest free
  range that fits is used; an empty heap is released, but for one per kind. A worker thread makes the
  next heap when half of the newest one is used.
- Render targets, depth buffers, volumes and textures over 16 MB keep memory of their own.
- The memory of a deleted texture is used again once the GPU is past the frame.
- Reused memory is not zero. Levels and faces that were not uploaded (or only partly) are set to zero
  before the texture is read, so it looks as it did with memory of its own.
- If there is no memory left for a texture, the game ends with the message a mesh buffer gives.
- Cost (sa12test `SA12_BENCH`, RTX 3060): 4,000 textures of 1.8 GB are made in 0.12 to 0.33 s instead of
  1.4 to 3.4 s; with their uploads in 0.5 to 0.7 s instead of 1.7 to 3.3 s (two of the twelve runs
  without the heaps took 8.8 and 26 s while other programs used the card). Not measured in game yet.

## Submits within a frame

ReadPixels, the first lock of a texture that was uploaded before, more than 512 MB of uploads in one
frame, and waiting for the card on a mode change submit the frame's work so far and wait for it. An
occlusion query asked with flush only submits (as `D3DGETDATA_FLUSH`); the material system asks again.
The 10 s log line `submits within frames` counts them by cause. The reference locks only lightmap
pages, before anything is uploaded to them, so a lock there never waits.

## Warm-up (`shaderapi_warmup`, sa12/warmup.h)

Pipelines are made before their first draw, by worker threads (all processors but one while
loading, a quarter or fewer in the map), and kept between sessions.

- **What is made.** `shadercache\warmup.use` records every pipeline drawn: pass state, dynamic
  combos, vertex format, topology, targets, shader files by name, and the maps it was drawn on.
  Once the map's name is known the pipelines recorded for it are queued. Each snapshot taken while
  materials precache is queued with the combos, formats and targets its shader pair was drawn with
  before (4 likely ones, up to 8 in all). Pipelines of other maps (1,500 at most) come last.
- **When.** `IShaderAPI::BeginFrame` (slot 161) is called before anything of a frame is drawn. The
  first frame with `IsInGame` and without `IsDrawingLoadingImage` waits for the recorded and likely
  pipelines, 4 s at most, and goes on when they are done. Both are read through the engine's
  exported `VEngineClient015` (slots 26, 28, 51); their code is compared before the first call, and
  on a mismatch there is no wait. Nothing is hooked.
- **Pipeline library.** `shadercache\pipelines-<vendor>-<device>-<subsystem>-<driver>-<versions>.lib`:
  an `ID3D12PipelineLibrary` behind a header with the card, driver version, `TranslatorVersion`,
  `WarmFormatVersion` and a checksum. A file that does not match, or that the driver refuses, is
  deleted and started again. Written when nothing is being made, and at shutdown.
- **A pipeline nobody foresaw** goes to the front of the queue. A frame waits 2 ms in all for such
  pipelines, then skips the draws until they are ready. A target drawn only once can therefore miss
  a draw, as it already could while a shader compiled.
- **Log.** `warm-up: the first frame of <map> waited ...`, `warm-up: background part done ...`, and
  every 10 s `pipelines in the last 10 s: ... not foreseen (a draw asked)`: that number should be
  near zero on a second visit.

Offline (sa12test, RTX 3060, each session a process of its own; `SA12_BENCH=1` for 960 snapshots,
192 to 384 distinct pipelines): a second session loads every pipeline from the library, waits
27 to 112 ms, and then compiles, makes and skips nothing; the pixels are the same as without the
warm-up. `SA12_WARMUP=1` runs the whole test with it on. Not measured in game yet.

## Tests

- Offline, before any in-game use:
  - every interface is created through the factory;
  - vtable slot checks against the installed binaries;
  - a scripted frame through the real interfaces, compared pixel for pixel with the
    stock module drawing the same calls.
- In game, `shaderapi_d3d12=1` against `=0`: frame-time percentiles from the module's
  30 s windows, and a capture of the car scene.

## Status

- Design and measurements: this document.
- Done (offline test `obj\sa12test.exe` PASS on an RTX 3060, with the D3D12 validation layer
  reporting 0 messages):
  - the export switch on the installed shaderapidx9.dll: patch, forward, restore;
  - the factory for all six interfaces; other names refused;
  - device manager, device, swap chain, dxsupport.cfg, hardware config (SM3 paths at DX level 95,
    HDR integer as the reference without `mat_hdr_level 3`);
  - shaders from the shipped `.vcs` files (loose and VPK), converted on first use;
  - shadow state to pipelines, meshes (static, dynamic, flex, colour), draws;
  - textures: VTF upload, locks, render targets, copies, readback, cube and volume, BC formats;
  - dynamic state: constants, matrices, fog, lights, stencil, clip planes, occlusion queries,
    command buffers, the GMod overrides.
  - fixed-function materials: the reference's texture stage setup (`sa12/ff.h`), drawn by
    generated shaders. There is no texture coordinate generation and no D3D9 fixed fog,
    because the reference has neither at DX level 95;
  - multiple render targets (targets 1-3), and the vertex ID stream for POSITION2.
- Runs in game since December 2026, on public servers too (RTX 3060 only). Black surfaces, z-fighting
  and flat colours were fixed and confirmed in game on 2026-12-16 (0.2.28).
- Open: a graphics card hang on 2026-12-16 (0.2.28). Faults that can cause one are fixed in 0.2.29;
  that they caused this one is not proven, and 0.2.29 has not been confirmed in game. See
  `known-issues.md`, issues 13 and 14.
- `shaderapi_d3d12` is still 0 by default: experimental, and not measured against the stock
  renderer under controlled conditions.
