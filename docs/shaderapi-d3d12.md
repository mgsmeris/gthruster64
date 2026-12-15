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
`GetFogMaxDensity`); their real names are not in the binaries. Which of 255/256 is the colour
blend and which the alpha blend is not settled. `sa12test` checks 14 slot numbers (read from the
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
- Done (offline test `obj\sa12test.exe` PASS on an RTX 3060):
  - the export switch on the installed shaderapidx9.dll: patch, forward, restore;
  - the factory for all six interfaces; other names refused;
  - device manager: DXGI adapters with a D3D12 device, modes, desktop mode, adapter info;
  - dxsupport.cfg reader;
  - `SetMode`: D3D12 device, command queue and flip-model swap chain;
  - hardware config: SM3 paths at DX level 95, HDR float.
- Every other interface method is a counted stub that logs its name once (`sa12_stubs.h`,
  generated by `gen_stubs.py`). The game cannot run on it yet: keep `shaderapi_d3d12=0`.
