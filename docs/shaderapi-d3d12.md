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
  shader API. It reads the four `shaderapi_*` switches and the eight `gfx_*` switches from
  `gthruster-options.txt` there, as the in-game module does.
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

## Image quality (`gfx_aniso`, `gfx_mip_bias`, `gfx_aa`, `gfx_shadow_res`; sa12/quality.h, aa.h)

Four switches, each its own line in `gthruster-options.txt` and its own entry on the launcher's Settings
screen. They apply only with `shaderapi_d3d12=1`. **With all four off nothing of them runs: the sampler
descriptions, pipelines, render targets and draws are those of the reference** (sa12test compares the
samplers byte for byte after switching each on and off again). `Sa12SetImageQuality` passes them from the
module to the shader API.

**Defaults: all four off.** The measurements this machine can make offline (RTX 3060):

| Option | Measured cost | Default and why |
|---|---|---|
| `gfx_aa` | +0.08 to 0.11 ms a frame at 1920x1080 on a worst-case picture (`SA12_BENCH=1`, "edge smoothing cost"): 1% of a 100 fps frame, 2% of a 200 fps one | Off. By the cost rule it would qualify at game frame rates; it stays off until the point where the scene ends (below) is confirmed in game |
| `gfx_aniso` | not measurable offline: the harness has no draw load that shows it. 16x costs a few percent on texture-bound scenes | Off until measured in game |
| `gfx_mip_bias` | the same sampling work as without it (one mip finer: more texels read, same taps) | Off until measured in game |
| `gfx_shadow_res` | four times the depth fill and memory of each shadow map (2048 is 16 MB a map, with a 24-bit depth buffer) | Off |

- **`gfx_aniso`.** A texture gets a 16x anisotropic sampler when it comes from a material: it has mips,
  is neither a render target, a depth texture, a volume nor a cube map, and its filter is trilinear or
  anisotropic with linear magnification. Interface and font textures have no mips, so they are left
  alone, as are point-filtered textures and anything a Lua override or a per-stage point filter sets
  afterwards (`StageSampler`). The engine's own anisotropy level (`SetAnisotropicLevel`) is not
  changed, so a texture the engine already filters anisotropically keeps working.
- **`gfx_mip_bias`.** The same set of textures gets `MipLODBias`: -0.5 with 16x anisotropic filtering
  (the extra samples along the long axis keep the finer mip from shimmering), -0.25 with plain
  trilinear filtering. A larger bias aliases fine, high-contrast textures (wires, grates) at a distance.
- **`gfx_aa`.** SMAA 1x-style morphological anti-aliasing, written in-house from the published
  description of the family (MLAA, SMAA), with no lookup textures: the coverage area of each edge
  pattern is computed in the shader. It runs on the finished back buffer, so Source's own
  post-processing (bloom, tone mapping, depth of field, screen effects through Lua) is already
  in the picture, and the interface drawn after it stays sharp.
  - *Passes (aa.h):* a copy of the back buffer; edges by luma with local contrast adaptation (threshold
    0.1, a pixel's edge must be at least half the strongest around it); weights (16 pixels searched
    each way, Z, L and U end shapes, the area under the line through the ends); the blend into the back
    buffer along the stronger axis. Flat pixels are copied exactly. About 0.1 ms at 1080p.
  - *Where the scene ends.* There is no call that says "the interface starts now", so a draw's projection
    tells it (`ClassifyProjection`): a perspective projection is the scene; an orthographic one that
    is not the identity (vgui's and the HUD's pixel-mapped one) is the interface; the identity is a
    full-screen post-processing pass and counts as neither. The first interface draw to the back
    buffer after scene draws smooths the picture, once a frame. A frame with scene draws and no
    interface draw is smoothed just before it is presented. Draws to other render targets (reflections,
    monitors, `render.RenderView` into a texture) never trigger or receive it.
  - Not done: temporal filtering, and shapes longer than the 16-pixel search (they get a gentler slope).
- **`gfx_shadow_res`.** The client asks for the flashlight depth textures through `r_flashlightdepthres`
  (1024; `clientshadowmgr.cpp`, `InitDepthTextureShadows`) and keeps the size the first texture came out
  with. A texture the shader API made larger than asked would be filled in its corner only, so the size
  is raised where the client reads it: once the ConVar exists, the module sets the value to 2048
  (int and float; the string is untouched, so a saved config keeps the player's setting). The client
  compares the value every frame and makes its shadow textures again at the new size. A larger value
  is left as it is. Render target creation in the shader API is unchanged.

In-game checks wanted: `gfx_aa` smooths the 3D view and leaves the HUD, menus and vgui text sharp, with
and without post-processing effects and with `cam.Start2D` scripts; `gfx_shadow_res` makes the
flashlight's shadow sharper without a hitch when it switches on; frame times with each option.

## Scene effects (`gfx_ssao`, `gfx_soft_shadows`, `gfx_hdr_tonemap`; sa12/ssao.h, tonemap.h, fullscreen.h)

Three switches in `gthruster-options.txt` and on the launcher's Settings screen (Experimental), all default off. With all off, sampler, pipeline, shader and render-target creation is byte-identical to before (the depth buffer stays D24S8; no pass runs; shader text and cache keys are unchanged).

**Where they run.** Ambient occlusion and the HDR curve are passes between the scene and the interface. The scene/interface boundary is the one the edge smoothing pass uses (projection class of the draws): the first interface draw after scene draws to the back buffer calls `Device::FinishScene()`; a frame with a scene and no interface is finished in `Present`. Order: occlusion, HDR curve, edge smoothing. A pass that fails to build or run logs once and turns itself off. `fullscreen.h` holds the shared part (fullscreen-triangle vertex shader, root signature, replace and multiply blend, barriers).

**gfx_ssao.** Ground-truth ambient occlusion (Jimenez et al. 2016), written from the paper: 2 slice directions per pixel, rotated by interleaved gradient noise, 6 steps per side, horizon search, cosine-weighted arc integral. View-space position comes from the depth buffer and the projection of the scene draws; the normal from the depth neighbours (the smaller difference on each axis). Each pixel's sum is divided by the sum of the same slices over an open surface, so flat surfaces give exactly 1 without clamping noise. The occlusion and its two blur passes (depth-aware) run at half size; the last pass reads it back at full size with depth weights and multiplies the back buffer by `pow(visibility, 1.4)` mixed 0.85 (converted to the back buffer's gamma). Sky (depth 1.0) and the view model are not darkened and do not occlude. The view model is drawn with `DepthRange(0, 0.1)` (viewrender.cpp), which reaches the shader API as the viewport's `MaxZ`; the scene draws to the back buffer whose viewport ends below 1 give that end (`Renderer::viewModelDepth`, the largest of the frame, 0 when no view model was drawn), and depths up to it are left alone. The depth buffer becomes `R24G8_TYPELESS` (SRV `R24_UNORM_X8`) only when the switch is on, at the next creation or mode change.
Cost at 1920x1080 on the RTX 3060 (`SA12_BENCH=1`): 0.29 to 0.32 ms per frame.
Limits: the picture is darkened after lighting, so it also darkens lit surfaces (a forward renderer has no separate ambient term); it has the screen's blind spots (nothing off-screen or behind a nearer surface occludes).

**gfx_soft_shadows.** The shadow compare of the flashlight and projected-texture shadow maps (`SampleCmpLevelZero` in the translated shader) becomes 16 Poisson taps of radius 2.5/1024 in map uv, each a hardware bilinear compare, rotated per pixel by interleaved gradient noise from `vPos`. Bias is unchanged. The option is `sm3::Options::softShadows`, bit 61 of the shader cache key; the warm-up replay stores it in the top bit of the recorded shadow mask (no format change).
Cost (compute test, a 1920x1080 screen where every pixel reads the map): 0.25 ms hardware, 0.38 ms filtered, so +0.13 ms when the whole screen is lit by the flashlight; nothing where no shadow map is read.

**gfx_hdr_tonemap.** Source's HDR here is integer HDR: the shaders multiply by the tonemap scale and write through the gamma table into the 8-bit back buffer, so highlights are already clipped in the shaders. A true tone map would need a float scene target, which the translated shaders' gamma lookup prevents. What is done is a display curve on the finished picture: `ACES(0.5135 x) / ACES(0.5135)` (Narkowicz fit) on 2.2-gamma-decoded values, normalised so black and white stay and middle grey (117) stays. It runs only when the map's HDR type is not none. Cost +0.02 to 0.03 ms (a copy of the back buffer plus one pass).

**gfx_ssr: not done, no switch.** Screen-space reflections need a per-pixel reflectivity and normal; this renderer has neither (forward shading, no G-buffer). Normals from depth are faceted on displacements and props, the scene is already clipped to LDR so there are no bright sources to reflect, and applying it to every pixel would put reflections on matte surfaces. Water already has planar reflection and refraction. Doing SSR properly means a normal and reflectivity target written by the material shaders, which is a change to every shader permutation, not a pass.

**Tests (sa12test).** Off: no pass has run and the depth is the reference format. AO on synthetic depth: a flat wall unchanged (darkest 255), a flat floor within 10 levels, a floor and wall crease darkened (mean 216 against 255), falloff ordering crease < near < far, far surfaces unchanged, sky and view-model columns exactly 255, 0 validation messages. HDR curve: black and white fixed, monotonic, within 1 level of the formula, middle grey kept, alpha kept; not run on a non-HDR map. Soft shadows: translation (off emits the hardware compare, on emits the filter, only bit 61 of the key differs, the filtered shader compiles), and on the card a 1024 map with an occluder edge: lit/shadowed far from the edge, midpoint 0.5, monotonic, penumbra several texels wide (hard compare: one texel). Triggers: depth readable after a mode change, occlusion once per frame at the first interface draw, scene-only frames finished in `Present`.

**Needs an in-game check.**
- AO: the view model and sky exclusion (the view model's range is taken from its viewport; a world surface closer than about 1.1 times the near plane falls in the same range and is left alone too); a wrong projection when a script draws a 3D view with another FOV (the projection is taken from the last full-depth-range scene draw); darkening of lit surfaces and of areas next to props; the half-size occlusion at thin geometry (fences, railings); frame time; that the depth type change takes effect after a mode change or restart.
- Soft shadows: acne or peter-panning at grazing angles (no receiver-plane bias); whether 2.5 texels of radius is the right softness; noise visible in motion; cost with the flashlight on large surfaces.
- HDR curve: the look (toe, per-channel hue shift, saturated colours), and that it stays off on non-HDR maps.

## Reversed depth (`gfx_reversed_z`; sa12/depth.h)

One switch, default off, read when the device is made. Stock Source depth is 24-bit fixed point, 0 at the near plane (7 units) and 1 at the far plane (30000), cleared to 1: a step is 3 units at 20000 units and 0.5 at 8000, so decals, overlays and props on the ground fight with the surface under them at a distance. With the switch on the renderer keeps depth as a 32-bit float with the near plane at 1 and the far plane at 0, cleared to 0, compared `GREATER`; a float's steps shrink with its value and the value falls with distance, so they are finer where the fixed point steps are coarse. Nothing outside the renderer sees it: `GetMatrix` returns the matrices the game set, `ClearBuffers` takes the stock clear, the shaders the game's own shaders. Offline (sa12test, a perspective scene of 7 and 30000): a square 0.1 to 1 unit behind another is covered by it at 1000, 8000 and 20000 units; the stock buffer lets the square behind show through at 20000 (all four gaps, tens of thousands of pixels).

**Why it is not on by default.** The rule for a default-on graphics switch is a pure bug fix with a cost near zero and no difference except what it fixes. The first two should hold but are not measured: the depth buffer is 8 bytes a pixel (float plus a stencil plane the hardware pads) against 4 for D24S8, 16 MB against 8 MB at 1920x1080, and the pipelines are the same number (the depth format is in the pipeline key already). The third cannot be proved offline: the translated game shaders (`stdshader_dx9.dll`, closed) may read a clip depth that this change reverses (below), and the depth-only clear quad of `ClearBuffersObeyStencil` comes from a closed shader. It becomes default once a session on the GMod shaders shows no difference except fewer fights (water, particles that fade near surfaces, shadows, the view model).

**Where it applies (every place).**
- The convention follows the depth format: D32_FLOAT and D32_FLOAT_S8X24_UINT buffers are reversed; D16 and D24 are stock (`IsReversedDepth`). It is latched at `Device::Create` (`Frame::reversedDepth`): the back buffer's depth is D32_FLOAT_S8X24 (typeless R32G8X24 with the readable view when `gfx_ssao` is on, SRV `R32_FLOAT_X8X24`), a depth texture made by the game (`NV_DST16/24`, `ATI_DST*`, `INTZ`, `RAWZ`) is D32_FLOAT (16 bit) or D32_FLOAT_S8X24 (24 bit), its optimised clear value is 0, and the texture library's own depth targets (`TextureSystemConfig::reversedDepth`, from `Sa12ReversedDepth()`) are made the same way, so every depth buffer a draw can meet is in one convention.
- Projection (`Transforms::ShaderProjection`, dynamic.h): clip depth z becomes w - z (column 2 of the projection is column 3 minus column 2). It goes into the vertex shader's `cModelViewProj` / `cViewProj` (c4-11), the fixed-function transform and the clip planes (`CommitClipPlanes`, so user clip planes are computed in the clip space that is drawn). The rows the shaders use for fog and soft-particle depth (`cModelViewProjZ`, c12, and `cViewProjZ`, c13) stay stock, as does `SetPSNearAndFarZ`.
- Viewport depth range: `[min, max]` becomes `[1 - max, 1 - min]` (the view model's `DepthRange(0, 0.1)` becomes 0.9 to 1). The clear quad of `ClearBuffersObeyStencilEx` is drawn with the range 0 to 0 (the far value) whatever its shader does with the position.
- Clears: depth clears take 0 (`ClearBuffers`, `Frame::Clear`; the stencil-only clear keeps its value).
- Compares: LESS and LESS_EQUAL swap with GREATER and GREATER_EQUAL in `Renderer::Cmp`; EQUAL, NOT_EQUAL, NEVER, ALWAYS and the stencil compares stay. This covers the occlusion queries (they count what passes the same test) and `ForceDepthFuncEquals`.
- Depth bias (`Renderer::PolygonOffset`): slope and constant bias change sign (nearer is larger), with the same step count of 2^24 per 1.0, which is a float's step for depth in [0.5, 1) and shrinks with the distance of the surface. The decal offset is +64 steps and +2 slope (stock -64, -2); the shadow map's bias is negated.
- Shadow maps: depth textures are D32_FLOAT with reversed values; the comparison samplers (`Renderer::compareSmp`, `Textures::Sampler`) use GREATER_EQUAL; the translator compares against `1 - z / w` (`sm3::Options::reversedZ`, bit 62 of the shader key, recorded in bit 30 of the warm-up's shadow mask), also in the filtered compare of `gfx_soft_shadows`. A pixel shader that writes its own depth writes `1 - depth` (no stock shader does).
- Ambient occlusion (`gfx_ssao`): the pass reads the reversed buffer: the distance is computed from the value directly (`depthB / (depthSign * value + depthBase - depthA)`), so the far end keeps the float's precision; sky and view model tests use the stock-equivalent depth. `Sa12RunOcclusion` takes stock depths and converts them.
- Not touched, with reasons: `ReadPixels` reads colour only (there is no depth readback); the swap chain, stencil and every colour format.

**Needs an in-game check.** Anything that reads the clip depth of the vertex position without the c12 or c13 rows would show reversed values: water and its refraction depth (`WaterCheap`, `Refract`), soft particles and sprite cards (dest alpha depth, depth feathering), the depth-write material (`depthwrite_vs20` passes the unreplaced `z` and `w` to `depthwrite_ps2x`, which uses `w / farPlane` as the SDK source reads, so shadow-map rendering should not change; check the flashlight's shadows against a stock run to confirm it), fog by depth, the view model against walls, decals and blood on walls, the `ClearBuffersObeyStencil` quad (the depth of a stencilled portal/mirror), and the flashlight and projected-texture shadows with `gfx_soft_shadows` on and off. Also `cam.Start3D` with custom depth ranges, and render targets used with depth by `render.*` scripts. The in-module path loads the texture library's depth buffers in the same convention, so check `gfx_reversed_z` with `mod_materialsystem` on as well.

## Tests

- Offline, before any in-game use (image quality: sa12/qualitytest.inc, run with sa12test):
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
  - scene effects (offline only, not yet seen in game): ambient occlusion, soft shadow filter, HDR curve; see "Scene effects".
- Runs in game since December 2026, on public servers too (RTX 3060 only). Black surfaces, z-fighting
  and flat colours were fixed and confirmed in game on 2026-12-16 (0.2.28).
- Open: a graphics card hang on 2026-12-16 (0.2.28). Faults that can cause one are fixed in 0.2.29;
  that they caused this one is not proven, and 0.2.29 has not been confirmed in game. See
  `known-issues.md`, issues 13 and 14.
- `shaderapi_d3d12` is still 0 by default: experimental, and not measured against the stock
  renderer under controlled conditions.
